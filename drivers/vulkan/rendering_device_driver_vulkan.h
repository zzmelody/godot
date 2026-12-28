/**************************************************************************/
/*  rendering_device_driver_vulkan.h                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/object/worker_thread_pool.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/paged_allocator.h"
#include "core/templates/rb_map.h"
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#include "drivers/vulkan/rendering_shader_container_vulkan.h"
#include "servers/rendering/rendering_device_driver.h"

#ifdef DEBUG_ENABLED
#ifndef _MSC_VER
#define _DEBUG
#endif
#endif
#include "core/os/condition_variable.h"

#include <thirdparty/re-spirv/re-spirv.h>
#include <thirdparty/vulkan/vk_mem_alloc.h>

#include <drivers/vulkan/godot_vulkan.h>

#include <atomic>
#ifdef ANDROID_ENABLED
#include <shared_mutex>
#endif

class FileAccess;

// Design principles:
// - Vulkan structs are zero-initialized and fields not requiring a non-zero value are omitted (except in cases where expresivity reasons apply).
class RenderingDeviceDriverVulkan : public RenderingDeviceDriver {
#ifdef TESTS_ENABLED
	friend class TestVulkanCompletionAccess;
	uint32_t test_fence_fault_phase = 0;
	VkResult test_fence_fault_result = VK_SUCCESS;
	bool test_submit_fault_applied = false;
	std::atomic<uint64_t> test_native_recycle_cv_waiting{ 0 };
	friend class TestQualificationVulkanAllocationAccess;
	uint32_t test_buffer_fault_stage = 0;
	uint32_t test_buffer_rollback_mask = 0;
	VkBuffer test_buffer_prefix = VK_NULL_HANDLE;
	VmaAllocation test_buffer_allocation_prefix = nullptr;
	uint32_t test_texture_fault_stage = 0;
	VkResult test_descriptor_free_error = VK_SUCCESS;
	uint32_t test_descriptor_free_calls = 0;
	uint32_t test_texture_rollback_mask = 0;
	VkImage test_texture_prefix = VK_NULL_HANDLE;
	VmaAllocation test_texture_allocation_prefix = nullptr;
#endif
	/*****************/
	/**** GENERIC ****/
	/*****************/

	struct CommandQueue;
	struct SwapChain;
	struct CommandBufferInfo;
	struct RenderPassInfo;
	struct Framebuffer;

	struct Queue {
		VkQueue queue = VK_NULL_HANDLE;
		uint32_t virtual_count = 0;
		uint32_t observation_index = 0;
		BinaryMutex submit_mutex;
	};

	struct SubgroupCapabilities {
		uint32_t size = 0;
		uint32_t min_size = 0;
		uint32_t max_size = 0;
		VkShaderStageFlags supported_stages = 0;
		VkSubgroupFeatureFlags supported_operations = 0;
		VkBool32 quad_operations_in_all_stages = false;
		bool size_control_is_supported = false;
		bool compute_full_subgroups_is_supported = false;
		bool required_size_compute_supported = false;
		uint32_t max_compute_workgroup_subgroups = 0;

		uint32_t supported_stages_flags_rd() const;
		String supported_stages_desc() const;
		uint32_t supported_operations_flags_rd() const;
		String supported_operations_desc() const;
	};

	struct ShaderCapabilities {
		bool shader_float16_is_supported = false;
		bool shader_int8_is_supported = false;
	};

	struct StorageBufferCapabilities {
		bool storage_buffer_16_bit_access_is_supported = false;
		bool uniform_and_storage_buffer_16_bit_access_is_supported = false;
		bool storage_push_constant_16_is_supported = false;
		bool storage_input_output_16 = false;
	};

	struct AccelerationStructureCapabilities {
		bool acceleration_structure_support = false;
		uint32_t min_acceleration_structure_scratch_offset_alignment = 0;
	};

	struct RaytracingCapabilities {
		bool raytracing_pipeline_support = false;
		uint32_t shader_group_handle_size = 0;
		uint32_t shader_group_handle_alignment = 0;
		uint32_t shader_group_handle_size_aligned = 0;
		uint32_t shader_group_base_alignment = 0;
		bool validation = false;
	};

	struct DeviceFunctions {
		PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
		PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
		PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
		PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
		PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
		PFN_vkGetBufferDeviceAddress GetBufferDeviceAddress = nullptr;
		PFN_vkCreateRenderPass2KHR CreateRenderPass2KHR = nullptr;
		PFN_vkCmdEndRenderPass2KHR EndRenderPass2KHR = nullptr;

		// Debug marker extensions.
		PFN_vkCmdDebugMarkerBeginEXT CmdDebugMarkerBeginEXT = nullptr;
		PFN_vkCmdDebugMarkerEndEXT CmdDebugMarkerEndEXT = nullptr;
		PFN_vkCmdDebugMarkerInsertEXT CmdDebugMarkerInsertEXT = nullptr;
		PFN_vkDebugMarkerSetObjectNameEXT DebugMarkerSetObjectNameEXT = nullptr;

		// Debug device fault.
		PFN_vkGetDeviceFaultInfoEXT GetDeviceFaultInfoEXT = nullptr;

		// Raytracing extensions.
		PFN_vkCreateAccelerationStructureKHR CreateAccelerationStructureKHR = nullptr;
		PFN_vkGetAccelerationStructureDeviceAddressKHR GetAccelerationStructureDeviceAddressKHR = nullptr;
		PFN_vkDestroyAccelerationStructureKHR DestroyAccelerationStructureKHR = nullptr;
		PFN_vkGetAccelerationStructureBuildSizesKHR GetAccelerationStructureBuildSizesKHR = nullptr;
		PFN_vkCmdBuildAccelerationStructuresKHR CmdBuildAccelerationStructuresKHR = nullptr;
		PFN_vkCreateRayTracingPipelinesKHR CreateRaytracingPipelinesKHR = nullptr;
		PFN_vkGetRayTracingShaderGroupHandlesKHR GetRayTracingShaderGroupHandlesKHR = nullptr;
		PFN_vkCmdTraceRaysKHR CmdTraceRaysKHR = nullptr;
	};
	// Debug marker extensions.
	VkDebugReportObjectTypeEXT _convert_to_debug_report_objectType(VkObjectType p_object_type);

	VkDevice vk_device = VK_NULL_HANDLE;
	RenderingContextDriverVulkan *context_driver = nullptr;
	RenderingContextDriver::Device context_device = {};
	uint32_t frame_count = 1;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties physical_device_properties = {};
	VkPhysicalDeviceFeatures physical_device_features = {};
	VkPhysicalDeviceFeatures requested_device_features = {};
	HashMap<CharString, bool> requested_device_extensions;
	HashSet<CharString> enabled_device_extension_names;
	TightLocalVector<TightLocalVector<Queue>> queue_families;
	TightLocalVector<VkQueueFamilyProperties> queue_family_properties;
	RDD::Capabilities device_capabilities;
	SubgroupCapabilities subgroup_capabilities;
	MultiviewCapabilities multiview_capabilities;
	FragmentShadingRateCapabilities fsr_capabilities;
	FragmentDensityMapCapabilities fdm_capabilities;
	ShaderCapabilities shader_capabilities;
	StorageBufferCapabilities storage_buffer_capabilities;
	RenderingShaderContainerFormatVulkan shader_container_format;
	bool buffer_device_address_support = false;
	bool bda_transfer_capable = false;
	bool bda_transfer_supported = false;
	std::atomic<uint8_t> bda_pipelines_init_state{ 0 };
	Mutex bda_transfer_init_mutex;
	VkPipelineLayout bda_transfer_pipeline_layout = VK_NULL_HANDLE;
	VkPipeline bda_scatter_copy_pipeline = VK_NULL_HANDLE;
	VkPipeline bda_bulk_clear_pipeline = VK_NULL_HANDLE;
	VkPipeline bda_particles_external_guard_fused_pipeline = VK_NULL_HANDLE;
	VkPipeline bda_wave_status_gather_batch_pipeline = VK_NULL_HANDLE;
	bool vulkan_memory_model_support = false;
	bool vulkan_memory_model_device_scope_support = false;
	AccelerationStructureCapabilities acceleration_structure_capabilities;
	bool ray_query_support = false;
	RaytracingCapabilities raytracing_capabilities;
	bool pipeline_cache_control_support = false;
	bool maintenance_4_support = false;
	bool device_fault_support = false;
	bool framebuffer_depth_resolve = false;
	bool debug_utils_enabled = false;
	uint32_t timestamp_valid_bits = 64;
#if defined(VK_TRACK_DEVICE_MEMORY)
	bool device_memory_report_support = false;
#endif
	bool device_local_host_visible_host_coherent_memory_support = false;
#if defined(SWAPPY_FRAME_PACING_ENABLED)
	// Swappy frame pacer for Android.
	bool swappy_frame_pacer_enable = false;
	uint8_t swappy_mode = 2; // See default value for display/window/frame_pacing/android/swappy_mode.
#endif
	DeviceFunctions device_functions;

	struct PendingFlushes {
		LocalVector<VmaAllocation> allocations;
		LocalVector<VkDeviceSize> offsets;
		LocalVector<VkDeviceSize> sizes;
	};

	PendingFlushes pending_flushes;

	struct PipelineStatistics {
		Ref<FileAccess> file_access;
		Mutex file_access_mutex;
	};

	PipelineStatistics pipeline_statistics;
	DriverWorkarounds driver_workarounds;
	BinaryMutex *powervr_rogue_shader_crash_workaround_mutex = nullptr;

	void _register_requested_device_extension(const CharString &p_extension_name, bool p_required);
	Error _initialize_device_extensions();
	void _check_driver_workarounds(const VkPhysicalDeviceProperties &p_device_properties, const VkPhysicalDeviceDriverPropertiesKHR *p_driver_properties);
	void _get_device_properties();
	Error _check_device_features();
	Error _check_device_capabilities();
	void _choose_vrs_capabilities();
	Error _add_queue_create_info(LocalVector<VkDeviceQueueCreateInfo> &r_queue_create_info);
	Error _initialize_device(const LocalVector<VkDeviceQueueCreateInfo> &p_queue_create_info);
	Error _initialize_allocator();
	Error _initialize_pipeline_cache();
	void _probe_bda_transfer_capability();
	bool _ensure_bda_transfer_pipelines_initialized();
	void _initialize_bda_transfer_pipelines_locked();
	void _destroy_bda_transfer_pipelines_locked();
	void _destroy_bda_transfer_pipelines();
	VkResult _create_render_pass(VkDevice p_device, const VkRenderPassCreateInfo2 *p_create_info, const VkAllocationCallbacks *p_allocator, VkRenderPass *p_render_pass);
	bool _release_image_semaphore(CommandQueue *p_command_queue, uint32_t p_semaphore_index, bool p_release_on_swap_chain);
	bool _recreate_image_semaphore(CommandQueue *p_command_queue, uint32_t p_semaphore_index, bool p_release_on_swap_chain);
	void _set_object_name(VkObjectType p_object_type, uint64_t p_object_handle, String p_object_name);

public:
	Error initialize(uint32_t p_device_index, uint32_t p_frame_count) override final;

private:
	/****************/
	/**** MEMORY ****/
	/****************/

	VmaAllocator allocator = nullptr;
	HashMap<uint32_t, VmaPool> small_allocs_pools;

	VmaPool _find_or_create_small_allocs_pool(uint32_t p_mem_type_index);

private:
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// It's a circular buffer.
	BufferID breadcrumb_buffer;
	uint32_t breadcrumb_offset = 0u;
	uint32_t breadcrumb_id = 0u;
#endif

public:
	/*****************/
	/**** BUFFERS ****/
	/*****************/
	struct BufferInfo {
		VkBuffer vk_buffer = VK_NULL_HANDLE;
		struct {
			VmaAllocation handle = nullptr;
			uint64_t size = UINT64_MAX;
		} allocation;
		uint64_t size = 0;
		uint64_t device_address = 0;
		VkBufferView vk_view = VK_NULL_HANDLE; // For texel buffers.
		// If dynamic buffer, then its range is [0; RenderingDeviceDriverVulkan::frame_count)
		// else it's UINT32_MAX.
		uint32_t frame_idx = UINT32_MAX;
		uint32_t map_count = 0;
		bool is_host_visible = false;

		bool is_dynamic() const { return frame_idx != UINT32_MAX; }
	};

	struct BufferDynamicInfo : BufferInfo {
		uint8_t *persistent_ptr = nullptr;
#ifdef DEBUG_ENABLED
		// For tracking that a persistent buffer isn't mapped twice in the same frame.
		uint64_t last_frame_mapped = 0;
#endif
	};

private:
	Mutex zero_staging_buffer_mutex;
	BufferID zero_staging_buffer;
	std::atomic<const BufferInfo *> zero_staging_buffer_info{ nullptr };

public:
	virtual BufferID buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) override final;
	virtual bool buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) override final;
	virtual void buffer_free(BufferID p_buffer) override final;
	virtual uint64_t buffer_get_allocation_size(BufferID p_buffer) override final;
	virtual uint8_t *buffer_map(BufferID p_buffer) override final;
	virtual uint8_t *buffer_map_observed(BufferID p_buffer, int64_t &r_native_code) override final;
	virtual void buffer_unmap(BufferID p_buffer) override final;
	virtual uint8_t *buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) override final;
	virtual uint64_t buffer_get_dynamic_offsets(Span<BufferID> p_buffers) override final;
	virtual void buffer_flush(BufferID p_buffer) override final;
	virtual uint64_t buffer_get_device_address(BufferID p_buffer) override final;

	/*****************/
	/**** TEXTURE ****/
	/*****************/

	struct TextureInfo {
		VkImage vk_image = VK_NULL_HANDLE;
		VkImageView vk_view = VK_NULL_HANDLE;
		DataFormat rd_format = DATA_FORMAT_MAX;
		VkImageCreateInfo vk_create_info = {};
		VkImageViewCreateInfo vk_view_create_info = {};
		struct {
			VmaAllocation handle = nullptr;
			VmaAllocationInfo info = {};
		} allocation; // All 0/null if just a view.
		bool is_subsampled = false;
		bool is_aliased = false;
#ifdef DEBUG_ENABLED
		bool created_from_extension = false;
		bool transient = false;
#endif
	};

	struct AliasingPoolInfo {
		VmaAllocation allocation = nullptr;
		uint64_t size = 0;
	};

	VkSampleCountFlagBits _ensure_supported_sample_count(TextureSamples p_requested_sample_count);
	void _fill_aliased_image_create_info(const TextureFormat &p_format, VkImageCreateInfo &r_create_info);

public:
	virtual TextureID texture_create(const TextureFormat &p_format, const TextureView &p_view) override final;
	virtual bool texture_get_aliasing_requirements(const TextureFormat &p_format, uint64_t &r_size, uint64_t &r_alignment, uint32_t &r_memory_type_bits) override final;
	virtual AliasingPoolID aliasing_pool_create(uint64_t p_size, uint32_t p_memory_type_bits) override final;
	virtual void aliasing_pool_free(AliasingPoolID p_pool) override final;
	virtual uint64_t aliasing_pool_get_size(AliasingPoolID p_pool) override final;
	virtual TextureID texture_create_aliased(const TextureFormat &p_format, const TextureView &p_view, AliasingPoolID p_pool, uint64_t p_offset) override final;
	virtual TextureSamples texture_get_nearest_supported_samples(const TextureFormat &p_format) override final;
	virtual TextureID texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) override final;
	virtual TextureID texture_create_shared(TextureID p_original_texture, const TextureView &p_view) override final;
	virtual TextureID texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) override final;
	virtual void texture_free(TextureID p_texture) override final;
	virtual uint64_t texture_get_allocation_size(TextureID p_texture) override final;
	virtual void texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) override final;
	virtual Vector<uint8_t> texture_get_data(TextureID p_texture, uint32_t p_layer) override final;
	virtual BitField<TextureUsageBits> texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) override final;
	virtual bool texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) override final;

	/*****************/
	/**** SAMPLER ****/
	/*****************/
public:
	virtual SamplerID sampler_create(const SamplerState &p_state) final override;
	virtual void sampler_free(SamplerID p_sampler) final override;
	virtual bool sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) override final;

	/**********************/
	/**** VERTEX ARRAY ****/
	/**********************/
private:
	struct VertexFormatInfo {
		TightLocalVector<VkVertexInputBindingDescription> vk_bindings;
		TightLocalVector<VkVertexInputAttributeDescription> vk_attributes;
		VkPipelineVertexInputStateCreateInfo vk_create_info = {};
	};

public:
	virtual VertexFormatID vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) override final;
	virtual void vertex_format_free(VertexFormatID p_vertex_format) override final;

	/******************/
	/**** BARRIERS ****/
	/******************/

	virtual void command_pipeline_barrier(
			CommandBufferID p_cmd_buffer,
			BitField<PipelineStageBits> p_src_stages,
			BitField<PipelineStageBits> p_dst_stages,
			VectorView<MemoryAccessBarrier> p_memory_barriers,
			VectorView<BufferBarrier> p_buffer_barriers,
			VectorView<TextureBarrier> p_texture_barriers,
			VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) override final;

	/****************/
	/**** FENCES ****/
	/****************/

private:
	struct PendingWaveCompletion {
		WaveCompletionCallback cb = nullptr;
		void *userdata = nullptr;
		uint64_t exec_seq = 0;
	};
	struct NativeCall {
		VkFence fence = VK_NULL_HANDLE;
		uint64_t serial = 0, registry = 0, epoch = 0;
		uint32_t queue = 0, observers = 0, waiters = 0;
		bool submitting = true, fence_owned = false, owns_fence = false, source_returned = false;
		std::atomic<int32_t> submit_result{ int32_t(VK_NOT_READY) };
		std::atomic<bool> completed{ false };
		LocalVector<PendingWaveCompletion> wave_completions;
	};
	BinaryMutex native_call_mutex;
	ConditionVariable native_call_returned;
	LocalVector<NativeCall *> native_calls;
	LocalVector<VkFence> free_native_fences;
	std::atomic<uint64_t> next_native_call_serial{ 1 };
	std::atomic<uint32_t> pending_wave_completion_count{ 0 };
	void _dispatch_wave_completions(LocalVector<PendingWaveCompletion> &p_list, bool p_succeeded);
	void _poll_pending_wave_completions();
	struct Fence {
		NativeCall *native_call = nullptr;
		VkFence vk_fence = VK_NULL_HANDLE;
		CommandQueue *queue_signaled_from = nullptr;
		uint64_t submission_serial = 0;
		uint64_t completed_serial = 0;
		bool armed = false;
		bool observed = false;
	};

	Error _native_call_prepare(Fence *, uint32_t, NativeCall *&);
	void _native_call_abort(NativeCall *);
	void _native_call_collect_locked(NativeCall *, LocalVector<PendingWaveCompletion> &r_completed_waves);
	void _native_fence_return_locked(Fence *, LocalVector<PendingWaveCompletion> &r_completed_waves);
	Error _fence_recycle(FenceID, uint64_t, bool);
	Error _native_call_recycle(uint64_t, bool);

public:
	Error qualification_prepare_segment(QueueCallReport &out, bool p_nonblocking = true) override {
		out = {};
		return OK;
	}
	bool native_issue_bound(NativeIssueKind p_kind, uint32_t p_commands, uint32_t &r_bound) const override {
		r_bound = p_kind == NativeIssueKind::PREPARE_SEGMENT ? 0 : uint32_t(p_commands != 0);
		return true;
	}
	bool native_call_observation_supported() const override { return true; }
	bool qualification_incremental_accounting_supported() const override { return true; }
	bool qualification_incremental_fact_bound(uint64_t p_graphs, uint32_t p_current, uint32_t &r_main, uint32_t &r_copy) const override {
		// On Vulkan, each nonempty main slot executes at most one vkQueueSubmit
		// (waits/signals share VkSubmitInfo) and qualification_prepare_segment
		// issues zero native calls.
		if (p_graphs > 4096) {
			return false;
		}
		const uint64_t bound = uint64_t(p_current) + (p_graphs + 1);
		if (bound > 4096) {
			return false;
		}
		r_main = uint32_t(bound);
		r_copy = 0;
		return true;
	}
	bool qualification_incremental_fact_bound_idle(uint64_t p_graphs, uint32_t &r_main, uint32_t &r_copy) const override {
		return qualification_incremental_fact_bound(p_graphs, 0, r_main, r_copy);
	}
	Error qualification_worker_source_quote(CommandBufferID p_command, QueueCallReport &r_prefix, uint32_t &r_future) const override {
		r_prefix = {};
		r_future = 1; // Transfer worker issues at most one vkQueueSubmit, with zero pending prefix records.
		return p_command ? OK : ERR_INVALID_PARAMETER;
	}
	uint32_t qualification_native_call_bound(uint32_t p_slots) const override {
		// Each nonempty main or transfer-worker slot makes one vkQueueSubmit;
		// waits/signals share that VkSubmitInfo. Segment preparation adds none.
		// The inherited profile checks frame validity and main+worker overflow.
		// This bounds retained submission sources, not WSI presentation facts.
		return p_slots <= 4096 ? p_slots : 0;
	}
	FencePollResult native_call_poll(uint64_t) override;
	FencePollResult native_call_wait(uint64_t) override;
	Error native_call_recycle(uint64_t) override;
	Error native_call_recycle_wait(uint64_t) override;
	Error native_call_retain(uint64_t) override;
	Error native_call_release(uint64_t) override;
	// This profile admits no presentation and executes at most one vkQueueSubmit
	// per command slot. Qualification separately charges graph facts above.
	uint32_t record_native_call_bound(uint32_t slots) const override { return slots; }
	virtual FenceID fence_create() override final;
	virtual Error fence_wait(FenceID p_fence) override final;
	virtual FencePollResult fence_poll(FenceID p_fence, uint64_t p_expected_submission_serial) override final;
	FencePollResult fence_wait_observed(FenceID p_fence, uint64_t p_expected_submission_serial) override;
	virtual Error fence_recycle(FenceID p_fence, uint64_t p_completed_serial) override final;
	Error fence_recycle_wait(FenceID p_fence, uint64_t p_completed_serial) override;
	virtual void fence_free(FenceID p_fence) override final;

	/********************/
	/**** SEMAPHORES ****/
	/********************/

	virtual SemaphoreID semaphore_create() override final;
	virtual void semaphore_free(SemaphoreID p_semaphore) override final;

	/******************/
	/**** COMMANDS ****/
	/******************/

	// ----- QUEUE FAMILY -----

	virtual CommandQueueFamilyID command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface = 0) override final;

	// ----- QUEUE -----
private:
	struct CommandQueue {
		LocalVector<VkSemaphore> image_semaphores;
		LocalVector<SwapChain *> image_semaphores_swap_chains;
		LocalVector<uint32_t> pending_semaphores_for_execute;
		LocalVector<uint32_t> pending_semaphores_for_fence;
		LocalVector<uint32_t> free_image_semaphores;
		LocalVector<Pair<Fence *, uint32_t>> image_semaphores_for_fences;
		uint32_t queue_family = 0;
		uint32_t queue_index = 0;
	};

public:
	virtual CommandQueueID command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue = false) override final;
	virtual Error command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) override final;
	virtual void command_queue_free(CommandQueueID p_cmd_queue) override final;

private:
	// ----- POOL -----

	struct CommandPool {
		VkCommandPool vk_command_pool = VK_NULL_HANDLE;
		CommandBufferType buffer_type = COMMAND_BUFFER_TYPE_PRIMARY;
		LocalVector<CommandBufferInfo *> command_buffers_created;
		// Per-pool scratch ring for BDA compute transfer descriptors (reset on command_pool_reset).
		struct RetiredBdaScratch {
			BufferID buffer;
			uint8_t *mapped = nullptr;
		};
		BufferID bda_scratch_buffer;
		uint8_t *bda_scratch_mapped = nullptr;
		uint64_t bda_scratch_address = 0;
		uint32_t bda_scratch_capacity = 0;
		uint32_t bda_scratch_offset = 0;
		LocalVector<RetiredBdaScratch> bda_retired_scratch_buffers;
	};

public:
	virtual CommandPoolID command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) override final;
	virtual bool command_pool_reset(CommandPoolID p_cmd_pool) override final;
	virtual void command_pool_free(CommandPoolID p_cmd_pool) override final;

private:
	// ----- BUFFER -----

	struct CommandBufferInfo {
		VkCommandBuffer vk_command_buffer = VK_NULL_HANDLE;
		CommandPool *owner_pool = nullptr;
		Framebuffer *active_framebuffer = nullptr;
		RenderPassInfo *active_render_pass = nullptr;
		LocalVector<PendingWaveCompletion> pending_wave_completions;
		// Deferred COMPUTE_SHADER_BIT (SHADER_WRITE) -> HOST_BIT (HOST_READ) barrier for BDA
		// batch transfers targeting HOST_VISIBLE readback buffers; flushed once at command_buffer_end.
		bool needs_bda_host_read_barrier = false;
		// True when this command buffer recorded a render pass targeting an acquired swapchain framebuffer.
		bool uses_swap_chain_framebuffer = false;
		// Per-command-buffer compute state cache to elide redundant Vulkan binds.
		static constexpr uint32_t MAX_TRACKED_COMPUTE_SETS = 8;
		VkPipeline bound_compute_pipeline = VK_NULL_HANDLE;
		VkPipelineLayout bound_compute_layout = VK_NULL_HANDLE;
		uint64_t bound_compute_pc_hash = 0;
		uint32_t bound_compute_dsl_count = 0;
		VkDescriptorSetLayout bound_compute_dsl[MAX_TRACKED_COMPUTE_SETS] = {};
		VkDescriptorSet bound_compute_sets[MAX_TRACKED_COMPUTE_SETS] = {};
		bool bound_compute_set_has_dynamic[MAX_TRACKED_COMPUTE_SETS] = {};

		void reset_compute_bind_cache() {
			bound_compute_pipeline = VK_NULL_HANDLE;
			bound_compute_layout = VK_NULL_HANDLE;
			bound_compute_pc_hash = 0;
			bound_compute_dsl_count = 0;
			for (uint32_t i = 0; i < MAX_TRACKED_COMPUTE_SETS; ++i) {
				bound_compute_dsl[i] = VK_NULL_HANDLE;
				bound_compute_sets[i] = VK_NULL_HANDLE;
				bound_compute_set_has_dynamic[i] = false;
			}
		}
	};

public:
	virtual CommandBufferID command_buffer_create(CommandPoolID p_cmd_pool) override final;
	virtual bool command_buffer_begin(CommandBufferID p_cmd_buffer) override final;
	virtual bool command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) override final;
	virtual void command_buffer_end(CommandBufferID p_cmd_buffer) override final;
	virtual void command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) override final;

	/********************/
	/**** SWAP CHAIN ****/
	/********************/

private:
	struct SwapChain {
		VkSwapchainKHR vk_swapchain = VK_NULL_HANDLE;
		RenderingContextDriver::SurfaceID surface = RenderingContextDriver::SurfaceID();
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkColorSpaceKHR color_space = VK_COLOR_SPACE_MAX_ENUM_KHR;
		RDD::ColorSpace rdd_color_space = RDD::COLOR_SPACE_MAX;
		float hdr_meta_peak_nits = 0.0f;
		float hdr_meta_paper_white_nits = 0.0f;
		TightLocalVector<VkImage> images;
		TightLocalVector<VkImageView> image_views;
		TightLocalVector<VkSemaphore> present_semaphores;
		TightLocalVector<FramebufferID> framebuffers;
		LocalVector<CommandQueue *> command_queues_acquired;
		LocalVector<uint32_t> command_queues_acquired_semaphores;
		RenderPassID render_pass;
		RenderPassID render_pass_dont_care;
		int pre_transform_rotation_degrees = 0;
		uint32_t image_index = 0;
#ifdef ANDROID_ENABLED
		uint64_t refresh_duration = 0;
#endif
	};

	void _apply_swap_chain_hdr_metadata(SwapChain *p_swap_chain);
	bool _determine_swap_chain_format(RenderingContextDriver::SurfaceID p_surface, VkFormat &r_format, VkColorSpaceKHR &r_color_space, RDD::ColorSpace &r_rdd_color_space, bool p_force_sdr = false);
	void _swap_chain_release(SwapChain *p_swap_chain);

public:
	virtual SwapChainID swap_chain_create(RenderingContextDriver::SurfaceID p_surface) override final;
	virtual Error swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) override final;
	virtual FramebufferID swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) override final;
	virtual RenderPassID swap_chain_get_render_pass(SwapChainID p_swap_chain) override final;
	virtual RenderPassID swap_chain_get_render_pass_dont_care(SwapChainID p_swap_chain) override final;
	virtual int swap_chain_get_pre_rotation_degrees(SwapChainID p_swap_chain) override final;
	virtual DataFormat swap_chain_get_format(SwapChainID p_swap_chain) override final;
	virtual ColorSpace swap_chain_get_color_space(SwapChainID p_swap_chain) override final;
	virtual bool swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) override final;
	virtual void swap_chain_set_max_fps(SwapChainID p_swap_chain, int p_max_fps) override final;
	virtual void swap_chain_free(SwapChainID p_swap_chain) override final;

private:
	/*********************/
	/**** FRAMEBUFFER ****/
	/*********************/

	struct Framebuffer {
		VkFramebuffer vk_framebuffer = VK_NULL_HANDLE;

		// Only filled in if the framebuffer uses a fragment density map with offsets. Unused otherwise.
		uint32_t fragment_density_map_offsets_layers = 0;

		// Only filled in by a framebuffer created by a swap chain. Unused otherwise.
		VkImage swap_chain_image = VK_NULL_HANDLE;
		VkImageSubresourceRange swap_chain_image_subresource_range = {};
		bool swap_chain_acquired = false;
	};

public:
	virtual FramebufferID framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) override final;
	virtual void framebuffer_free(FramebufferID p_framebuffer) override final;

	/****************/
	/**** SHADER ****/
	/****************/
private:
	struct ShaderInfo {
		String name;
		VkShaderStageFlags vk_push_constant_stages = 0;
		uint32_t push_constant_size = 0;
		uint32_t compute_local_size[3] = { 0, 0, 0 };
		bool uses_subgroup_ops = false;
		TightLocalVector<VkPipelineShaderStageCreateInfo> vk_stages_create_info;
		TightLocalVector<VkDescriptorSetLayout> vk_descriptor_set_layouts;
		TightLocalVector<respv::Shader> respv_stage_shaders;
		TightLocalVector<Vector<uint8_t>> spirv_stage_bytes;
		TightLocalVector<uint64_t> original_stage_size;
		VkPipelineLayout vk_pipeline_layout = VK_NULL_HANDLE;
	};
#ifdef ANDROID_ENABLED
	std::shared_mutex respv_shaders_mutex;
	HashSet<ShaderInfo *> respv_tracked_shaders;
#endif

	struct DescriptorSetLayoutBindingKey {
		uint32_t binding = 0;
		VkDescriptorType descriptor_type = VK_DESCRIPTOR_TYPE_SAMPLER;
		uint32_t descriptor_count = 0;
		VkShaderStageFlags stage_flags = 0;
		Vector<uint64_t> immutable_samplers;

		bool operator==(const DescriptorSetLayoutBindingKey &p_other) const {
			if (binding != p_other.binding || descriptor_type != p_other.descriptor_type ||
					descriptor_count != p_other.descriptor_count || stage_flags != p_other.stage_flags ||
					immutable_samplers.size() != p_other.immutable_samplers.size()) {
				return false;
			}
			for (int64_t i = 0; i < immutable_samplers.size(); ++i) {
				if (immutable_samplers[i] != p_other.immutable_samplers[i]) {
					return false;
				}
			}
			return true;
		}
	};

	struct DescriptorSetLayoutKey {
		Vector<DescriptorSetLayoutBindingKey> bindings;

		bool operator==(const DescriptorSetLayoutKey &p_other) const {
			if (bindings.size() != p_other.bindings.size()) {
				return false;
			}
			for (int64_t i = 0; i < bindings.size(); ++i) {
				if (!(bindings[i] == p_other.bindings[i])) {
					return false;
				}
			}
			return true;
		}
	};

	struct DescriptorSetLayoutKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const DescriptorSetLayoutKey &p_key) {
			uint32_t h = hash_murmur3_one_32(uint32_t(p_key.bindings.size()));
			for (int64_t i = 0; i < p_key.bindings.size(); ++i) {
				const DescriptorSetLayoutBindingKey &b = p_key.bindings[i];
				h = hash_murmur3_one_32(b.binding, h);
				h = hash_murmur3_one_32(uint32_t(b.descriptor_type), h);
				h = hash_murmur3_one_32(b.descriptor_count, h);
				h = hash_murmur3_one_32(uint32_t(b.stage_flags), h);
				h = hash_murmur3_one_32(uint32_t(b.immutable_samplers.size()), h);
				for (int64_t j = 0; j < b.immutable_samplers.size(); ++j) {
					h = hash_murmur3_one_64(b.immutable_samplers[j], h);
				}
			}
			return hash_fmix32(h);
		}
	};

	struct PipelineLayoutKey {
		Vector<uint64_t> set_layouts;
		VkShaderStageFlags push_constant_stages = 0;
		uint32_t push_constant_size = 0;

		bool operator==(const PipelineLayoutKey &p_other) const {
			if (push_constant_stages != p_other.push_constant_stages ||
					push_constant_size != p_other.push_constant_size ||
					set_layouts.size() != p_other.set_layouts.size()) {
				return false;
			}
			for (int64_t i = 0; i < set_layouts.size(); ++i) {
				if (set_layouts[i] != p_other.set_layouts[i]) {
					return false;
				}
			}
			return true;
		}
	};

	struct PipelineLayoutKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const PipelineLayoutKey &p_key) {
			uint32_t h = hash_murmur3_one_32(uint32_t(p_key.set_layouts.size()));
			for (int64_t i = 0; i < p_key.set_layouts.size(); ++i) {
				h = hash_murmur3_one_64(p_key.set_layouts[i], h);
			}
			h = hash_murmur3_one_32(uint32_t(p_key.push_constant_stages), h);
			h = hash_murmur3_one_32(p_key.push_constant_size, h);
			return hash_fmix32(h);
		}
	};

	Mutex layout_cache_mutex;
	HashMap<DescriptorSetLayoutKey, VkDescriptorSetLayout, DescriptorSetLayoutKeyHasher> descriptor_set_layout_cache;
	HashMap<PipelineLayoutKey, VkPipelineLayout, PipelineLayoutKeyHasher> pipeline_layout_cache;
	HashSet<uint64_t> named_pooled_dsls;
	HashSet<uint64_t> named_pooled_pipeline_layouts;

	VkResult _acquire_descriptor_set_layout(const VkDescriptorSetLayoutCreateInfo &p_create_info, VkDescriptorSetLayout &r_layout);
	VkResult _acquire_pipeline_layout(const VkDescriptorSetLayout *p_set_layouts, uint32_t p_set_layout_count, VkShaderStageFlags p_push_constant_stages, uint32_t p_push_constant_size, VkPipelineLayout &r_layout);
	static void _scan_compute_spirv_subgroup_metadata(const uint8_t *p_bytes, uint32_t p_size, uint32_t r_local_size[3], bool &r_uses_subgroup_ops);
	void _apply_compute_subgroup_size_control(const uint32_t p_local_size[3], bool p_uses_subgroup_ops, VkPipelineShaderStageCreateInfo &r_stage, VkPipelineShaderStageRequiredSubgroupSizeCreateInfo &r_req_info) const;

	struct PrewarmTaskData {
		RenderingDeviceDriverVulkan *driver = nullptr;
		Ref<RenderingShaderContainer> container;
	};
	Mutex prewarm_mutex;
	HashSet<uint64_t> prewarmed_container_hashes;
	LocalVector<WorkerThreadPool::TaskID> prewarm_tasks;
	std::atomic<bool> prewarm_tearing_down{ false };
	std::atomic<uint64_t> prewarm_dirty_pipelines{ 0 };
	static void _prewarm_compute_task(void *p_userdata);
	void _prewarm_compute_container_sync(const Ref<RenderingShaderContainer> &p_shader_container);
	void _join_prewarm_tasks();

public:
	virtual ShaderID shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) override final;
	virtual Error shader_prewarm_container_async(const Ref<RenderingShaderContainer> &p_shader_container, bool p_wait_ready = false) override final;
	bool shader_retire_ready_nonblocking(ShaderID p_shader) const override { return bool(p_shader); }
	virtual void shader_free(ShaderID p_shader) override final;

	virtual void shader_destroy_modules(ShaderID p_shader) override final;
	/*********************/
	/**** UNIFORM SET ****/
	/*********************/

	// Descriptor sets require allocation from a pool.
	// The documentation on how to use pools properly
	// is scarce, and the documentation is strange.
	//
	// Basically, you can mix and match pools as you
	// like, but you'll run into fragmentation issues.
	// Because of this, the recommended approach is to
	// create a pool for every descriptor set type, as
	// this prevents fragmentation.
	//
	// This is implemented here as a having a list of
	// pools (each can contain up to 64 sets) for each
	// set layout. The amount of sets for each type
	// is used as the key.

private:
	static const uint32_t MAX_UNIFORM_POOL_ELEMENT = 65535;

	struct DescriptorSetPoolKey {
		uint16_t uniform_type[UNIFORM_TYPE_MAX] = {};

		bool operator<(const DescriptorSetPoolKey &p_other) const {
			return memcmp(uniform_type, p_other.uniform_type, sizeof(uniform_type)) < 0;
		}
	};

	using DescriptorSetPools = RBMap<DescriptorSetPoolKey, HashMap<VkDescriptorPool, uint32_t>>;
	DescriptorSetPools descriptor_set_pools;
	Mutex descriptor_set_mutex;
	uint64_t qualification_unknown_descriptors = 0;
	uint32_t max_descriptor_sets_per_pool = 0;

	HashMap<int, DescriptorSetPools> linear_descriptor_set_pools;
	bool linear_descriptor_pools_enabled = true;
	VkDescriptorPool _descriptor_set_pool_create(const DescriptorSetPoolKey &p_key, bool p_linear_pool);
	void _descriptor_set_pool_unreference(DescriptorSetPools::Iterator p_pool_sets_it, VkDescriptorPool p_vk_descriptor_pool, int p_linear_pool_index);

	// Global flag to toggle usage of immutable sampler when creating pipeline layouts.
	// It cannot change after creating the PSOs, since we need to skipping samplers when creating uniform sets.
	bool immutable_samplers_enabled = true;

	struct UniformSetInfo {
		VkDescriptorSet vk_descriptor_set = VK_NULL_HANDLE;
		VkDescriptorPool vk_descriptor_pool = VK_NULL_HANDLE;
		VkDescriptorPool vk_linear_descriptor_pool = VK_NULL_HANDLE;
		bool qualification_return_unknown = false;
		VkResult qualification_return_error = VK_SUCCESS;
		DescriptorSetPools::Iterator pool_sets_it;
		TightLocalVector<BufferInfo const *, uint32_t> dynamic_buffers;
	};

	bool adreno_5xx_empty_descriptor_set_layout_workaround = false;
	bool adreno_8xx_disable_respv_workaround = false;
	Error last_uniform_set_create_error = OK;

public:
	virtual UniformSetID uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) override final;
	virtual Error take_last_uniform_set_create_error() override final;
	virtual void linear_uniform_set_pools_reset(int p_linear_pool_index) override final;
	virtual void uniform_set_free(UniformSetID p_uniform_set) override final;
	QualificationDescriptorReturn qualification_uniform_set_free(UniformSetID p_uniform_set) override;
	virtual bool uniform_sets_have_linear_pools() const override final;
	virtual uint32_t uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const override final;

	// ----- COMMANDS -----

	virtual void command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) override final;

	/******************/
	/**** TRANSFER ****/
	/******************/

	virtual void command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) override final;
	virtual void command_clear_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchClear> p_clears) override final;
	virtual void command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) override final;
	virtual void command_copy_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchCopy> p_copies) override final;
	virtual bool command_wave_status_gather(
			CommandBufferID p_cmd_buffer,
			BufferID p_dst_status_buffer,
			uint64_t p_dst_slot_byte_offset,
			uint64_t p_wave_exec_seq,
			uint32_t p_fault_count,
			uint32_t p_gate_count,
			uint32_t p_count_count,
			VectorView<WaveStatusGatherDesc> p_gathers,
			WaveCompletionCallback p_completion_callback,
			void *p_completion_userdata) override final;
	virtual bool command_wave_status_gather_batch(
			CommandBufferID p_cmd_buffer,
			VectorView<WaveStatusGatherBatchItem> p_items,
			VectorView<WaveStatusGatherDesc> p_all_gathers) override final;
	virtual void poll_wave_completions() override final;
	virtual bool supports_compute_batch_transfers() const override final { return bda_transfer_capable; }
	virtual bool supports_particles_external_guard_fused_batch() const override final;
	virtual void command_particles_external_guard_fused_batch(CommandBufferID p_cmd_buffer, VectorView<ParticlesExternalGuardFusedDesc> p_descs, bool p_any_host_visible_dst) override final;

private:
	bool _bda_scratch_upload(CommandBufferInfo *p_cmd_buffer, const void *p_data, uint32_t p_bytes, uint64_t *r_address);
	VkBuffer _get_zero_staging_vk_buffer();
	void _command_clear_buffer_batch_transfer(CommandBufferID p_cmd_buffer, VectorView<BufferBatchClear> p_clears, bool p_wrap_compute_barriers);
	void _command_copy_buffer_batch_transfer(CommandBufferID p_cmd_buffer, VectorView<BufferBatchCopy> p_copies, bool p_wrap_compute_barriers);

public:
	virtual void command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) override final;
	virtual void command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) override final;
	virtual void command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) override final;
	virtual void command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) override final;

	virtual void command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) override final;
	virtual void command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) override final;

	/******************/
	/**** PIPELINE ****/
	/******************/
private:
	struct PipelineCacheHeader {
		uint32_t magic = 0;
		uint32_t data_size = 0;
		uint64_t data_hash = 0;
		uint32_t vendor_id = 0;
		uint32_t device_id = 0;
		uint32_t driver_version = 0;
		uint8_t uuid[VK_UUID_SIZE] = {};
		uint8_t driver_abi = 0;
	};

	struct PipelineCache {
		String file_path;
		size_t current_size = 0;
		Vector<uint8_t> buffer; // Header then data.
		VkPipelineCache vk_cache = VK_NULL_HANDLE;
		bool load_rejected = false;
	};

	static int caching_instance_count;
	Mutex pipeline_cache_mutex;
	// Serialize vkCreate*Pipelines against the shared VkPipelineCache on mobile
	// GPU vendor families whose shader compiler backends (e.g. ARM Mali cmpbe_v2,
	// Imagination PowerVR) are documented to race or heap-corrupt under
	// multi-threaded parallel pipeline compilation.
	Mutex vendor_pipeline_compile_mutex;
	bool serialize_pipeline_compiles = false;
	std::atomic<uint32_t> active_pipeline_compiles{ 0 };
	std::atomic<uint32_t> active_pipeline_cache_users{ 0 };
	PipelineCache pipelines_cache;
	String pipeline_cache_id;
	HashMap<uint64_t, bool> has_comp_alpha;

	void _fill_pipeline_cache_header(PipelineCacheHeader &r_header, uint32_t p_data_size, uint64_t p_data_hash) const;
	bool _validate_pipeline_cache_blob(const Vector<uint8_t> &p_data, const uint8_t *&r_payload_ptr, size_t &r_payload_size) const;
	Vector<uint8_t> _serialize_vk_pipeline_cache(VkPipelineCache p_vk_cache, size_t *r_actual_size, bool p_allow_reset_oversized, PipelineCacheSerializeStatus *r_status);

public:
	virtual void pipeline_free(PipelineID p_pipeline) override final;

	// ----- BINDING -----

	virtual void command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_first_index, VectorView<uint32_t> p_data) override final;

	// ----- CACHE -----

	virtual bool pipeline_cache_create(const Vector<uint8_t> &p_data) override final;
	virtual void pipeline_cache_free() override final;
	virtual size_t pipeline_cache_query_size() override final;
	virtual Vector<uint8_t> pipeline_cache_serialize() override final;
	virtual Vector<uint8_t> pipeline_cache_serialize_merged(const Vector<uint8_t> &p_existing_disk_blob, PipelineCacheSerializeStatus *r_status = nullptr) override final;
	virtual bool pipeline_cache_has_active_compiles() const override final { return active_pipeline_compiles.load(std::memory_order_acquire) > 0; }
	virtual bool pipeline_cache_tracks_dirty_compiles() const override final { return pipeline_cache_control_support; }
	virtual uint64_t pipeline_cache_take_dirty_count() override final {
		if (prewarm_dirty_pipelines.load(std::memory_order_acquire) == 0) {
			return 0;
		}
		return prewarm_dirty_pipelines.exchange(0u, std::memory_order_acq_rel);
	}
	virtual bool pipeline_cache_release_ram() override final;
	virtual void purge_compiler_heap() override final;
	virtual uint64_t shader_trim_cached_ir() override final;
	virtual bool pipeline_cache_take_load_rejected() override final {
		MutexLock cache_lock(pipeline_cache_mutex);
		const bool rejected = pipelines_cache.load_rejected;
		pipelines_cache.load_rejected = false;
		return rejected;
	}
	virtual void pipeline_cache_wait_pending_tasks() override final;
	virtual bool pipeline_cache_wait_idle_bounded(uint32_t p_timeout_ms) override final;

	/*******************/
	/**** RENDERING ****/
	/*******************/

private:
	// ----- SUBPASS -----

	struct RenderPassInfo {
		VkRenderPass vk_render_pass = VK_NULL_HANDLE;
		bool uses_fragment_density_map = false;
	};

public:
	virtual RenderPassID render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) override final;
	virtual void render_pass_free(RenderPassID p_render_pass) override final;

	// ----- COMMANDS -----

	virtual void command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) override final;
	virtual void command_end_render_pass(CommandBufferID p_cmd_buffer) override final;
	virtual void command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) override final;
	virtual void command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) override final;
	virtual void command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) override final;
	virtual void command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) override final;

	// Binding.
	virtual void command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) override final;
	virtual void command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) override final;

	// Drawing.
	virtual void command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) override final;
	virtual void command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) override final;
	virtual void command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) override final;
	virtual void command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) override final;
	virtual void command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) override final;
	virtual void command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) override final;

	// Buffer binding.
	virtual void command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) override final;
	virtual void command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) override final;

	// Dynamic state.
	virtual void command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) override final;
	virtual void command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) override final;

	// ----- PIPELINE -----

	virtual PipelineID render_pipeline_create(
			ShaderID p_shader,
			VertexFormatID p_vertex_format,
			RenderPrimitive p_render_primitive,
			PipelineRasterizationState p_rasterization_state,
			PipelineMultisampleState p_multisample_state,
			PipelineDepthStencilState p_depth_stencil_state,
			PipelineColorBlendState p_blend_state,
			VectorView<int32_t> p_color_attachments,
			BitField<PipelineDynamicStateFlags> p_dynamic_state,
			RenderPassID p_render_pass,
			uint32_t p_render_subpass,
			VectorView<PipelineSpecializationConstant> p_specialization_constants) override final;

	/*****************/
	/**** COMPUTE ****/
	/*****************/

	// ----- COMMANDS -----

	// Binding.
	virtual void command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) override final;
	virtual void command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) override final;

	// Dispatching.
	virtual void command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) override final;
	virtual void command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) override final;
	virtual void command_compute_memory_barrier(CommandBufferID p_cmd_buffer) override final;
	virtual void command_compute_memory_barrier_compute_only(CommandBufferID p_cmd_buffer) override final;

	// ----- PIPELINE -----

	virtual PipelineID compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) override final;

	/********************/
	/**** RAYTRACING ****/
	/********************/

	// ----- ACCELERATION STRUCTURE -----

	struct AccelerationStructureInfo {
		VkAccelerationStructureKHR vk_acceleration_structure = VK_NULL_HANDLE;
		VkDeviceAddress device_address = 0;
		// Buffer used for the structure
		RDD::BufferID buffer;

		// Alignment of the scratch buffer for building the structure
		uint32_t scratch_alignment;
		// Size of the scratch buffer for building the structure
		uint32_t scratch_size;

		// Required for building
		TightLocalVector<VkAccelerationStructureGeometryKHR> geometries;
		VkAccelerationStructureBuildGeometryInfoKHR build_info;
		TightLocalVector<VkAccelerationStructureBuildRangeInfoKHR> range_infos;
	};

	virtual AccelerationStructureID blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) override final;
	virtual bool blas_format_supported(DataFormat p_format) const override final;
	virtual AccelerationStructureID tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) override final;
	virtual void acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) override final;
	virtual void acceleration_structure_free(AccelerationStructureID p_acceleration_structure) override final;
	virtual uint32_t acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) override final;

private:
	bool _acceleration_structure_create(VkAccelerationStructureTypeKHR p_type, VkAccelerationStructureBuildSizesInfoKHR p_size_info, AccelerationStructureInfo *r_accel_info);

private:
	VkStridedDeviceAddressRegionKHR _sbt_to_vk_strided_device_address_region(const ShaderBindingTable &p_sbt);

public:
	// ----- COMMANDS -----
	virtual void command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) override final;
	virtual void command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) override final;
	virtual void command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) override final;
	virtual void command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) override final;
	virtual void command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) override final;

public:
	// ----- PIPELINE -----
	virtual RaytracingPipelineID raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) override final;
	virtual void raytracing_pipeline_free(RaytracingPipelineID p_pipeline) override final;

	virtual bool raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) override final;

	/*****************/
	/**** QUERIES ****/
	/*****************/

	// ----- TIMESTAMP -----

	// Basic.
	virtual QueryPoolID timestamp_query_pool_create(uint32_t p_query_count) override final;
	virtual void timestamp_query_pool_free(QueryPoolID p_pool_id) override final;
	virtual void timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) override final;
	virtual uint64_t timestamp_query_result_to_time(uint64_t p_result) override final;

	// Commands.
	virtual void command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) override final;
	virtual void command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) override final;
#ifdef ANDROID_ENABLED
private:
	std::atomic<uint64_t> android_frame_vsync_wait_ns{ 0 };

public:
	virtual uint64_t take_frame_vsync_wait_ns() override final {
		return android_frame_vsync_wait_ns.exchange(0u, std::memory_order_acq_rel);
	}
#endif

	/****************/
	/**** LABELS ****/
	/****************/

	virtual void command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) override final;
	virtual void command_end_label(CommandBufferID p_cmd_buffer) override final;

	/****************/
	/**** DEBUG *****/
	/****************/
	virtual void command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) override final;
	void print_lost_device_info();
	void on_device_lost() const;
	static String get_vulkan_result(VkResult err);

	/********************/
	/**** SUBMISSION ****/
	/********************/

	virtual void begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) override final;
	virtual void end_segment() override final;

	/**************/
	/**** MISC ****/
	/**************/

	virtual void set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) override final;
	virtual uint64_t get_resource_native_handle(DriverResource p_type, ID p_driver_id) override final;
	virtual uint64_t get_total_memory_used() override final;
	virtual uint64_t get_lazily_memory_used() override final;
	virtual uint64_t limit_get(Limit p_limit) override final;
	virtual uint64_t api_trait_get(ApiTrait p_trait) override final;
	virtual bool has_feature(Features p_feature) override final;
	virtual const MultiviewCapabilities &get_multiview_capabilities() override final;
	virtual const FragmentShadingRateCapabilities &get_fragment_shading_rate_capabilities() override final;
	virtual const FragmentDensityMapCapabilities &get_fragment_density_map_capabilities() override final;
	virtual String get_api_name() const override final;
	virtual String get_api_version() const override final;
	virtual String get_pipeline_cache_uuid() const override final;
	virtual const Capabilities &get_capabilities() const override final;
	virtual const RenderingShaderContainerFormat &get_shader_container_format() const override final;

	virtual bool is_composite_alpha_supported(CommandQueueID p_queue) const override final;

	virtual DriverWorkarounds get_driver_workarounds() const override final;

private:
	/*********************/
	/**** BOOKKEEPING ****/
	/*********************/

	using VersatileResource = VersatileResourceTemplate<
			BufferInfo,
			TextureInfo,
			VertexFormatInfo,
			ShaderInfo,
			UniformSetInfo,
			RenderPassInfo,
			CommandBufferInfo>;
	PagedAllocator<VersatileResource, true> resources_allocator;

	/******************/

public:
	RenderingDeviceDriverVulkan(RenderingContextDriverVulkan *p_context_driver);
	virtual ~RenderingDeviceDriverVulkan();
};

using VKC = RenderingContextDriverVulkan;
