/**************************************************************************/
/*  rendering_device_driver_vulkan.cpp                                    */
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

#include "core/profiling/qa_pipeline_interval.h"
#include "core/io/native_drain_diagnostic.h"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#ifdef ANDROID_ENABLED
#include <mutex>
#endif
#include <optional>
/**************************************************************************/
/*  rendering_device_driver_vulkan.cpp                                    */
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

#include "rendering_device_driver_vulkan.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/templates/fixed_vector.h"
#include "drivers/vulkan/vulkan_fence_wait.h"
#include "drivers/vulkan/vulkan_hooks.h"

#ifdef ANDROID_ENABLED
#include <android/log.h>
#include <dlfcn.h>
#include <time.h>
static inline int64_t _android_monotonic_time_ns() {
	struct timespec ts = {};
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}
static inline uint64_t _android_pipeline_ticks_usec() {
	OS *os = OS::get_singleton();
	return os ? os->get_ticks_usec() : 0u;
}
static void _android_purge_scudo_now() {
	using MalloptFn = int (*)(int, int);
	static MalloptFn s_mallopt = reinterpret_cast<MalloptFn>(dlsym(RTLD_DEFAULT, "mallopt"));
	if (s_mallopt) {
		constexpr int kAndroidMalloptPurgeAll = -104; // M_PURGE_ALL (Android 14+ Scudo)
		constexpr int kAndroidMalloptPurge = -101; // M_PURGE (Android 8+ Bionic)
		if (s_mallopt(kAndroidMalloptPurgeAll, 0) == 0) {
			s_mallopt(kAndroidMalloptPurge, 0);
		}
	}
}
static inline uint64_t _android_frames_drawn() {
	Engine *engine = Engine::get_singleton();
	return engine != nullptr ? engine->get_frames_drawn() : 0ull;
}
static void _android_maybe_purge_vendor_compiler_heap(uint64_t p_elapsed_usec) {
	// Keep steady-state live frames (frames_drawn > 180) 100% purge-free so
	// mallopt(M_PURGE_ALL, 0) global Scudo locks never hitch gameplay.
	// During boot/prewarm (frames_drawn <= 2), purge every 8 cold compiles.
	// During startup/warmup (2 < frames_drawn <= 180), allow at most 2 bounded
	// cold-PSO burst purges so Adreno libllvm-glnext arenas don't stay pinned
	// (+100-148 MiB) across the entire run.
	constexpr uint64_t kBootPrewarmMaxFrames = 2ull;
	constexpr uint64_t kWarmupPurgeMaxFrames = 180ull;
	constexpr uint32_t kMaxWarmupPurges = 2u;
	constexpr uint64_t kColdCompileThresholdUsec = 2000u;

	if (p_elapsed_usec < kColdCompileThresholdUsec) {
		return;
	}

	const uint64_t frames_drawn = _android_frames_drawn();
	if (frames_drawn > kWarmupPurgeMaxFrames) {
		return;
	}

	static std::atomic<uint32_t> s_cold_compile_counter{ 0 };
	static std::atomic<uint32_t> s_warmup_purges_done{ 0 };
	if (frames_drawn <= kBootPrewarmMaxFrames) {
		if ((s_cold_compile_counter.fetch_add(1u, std::memory_order_relaxed) & 7u) == 7u) {
			RenderingDeviceDriver::scudo_purge_register_callback(&_android_purge_scudo_now);
			if (!RenderingDeviceDriver::scudo_purge_defer_record_if_active()) {
				_android_purge_scudo_now();
			}
		}
		return;
	}

	if (s_warmup_purges_done.load(std::memory_order_acquire) >= kMaxWarmupPurges) {
		return;
	}
	if ((s_cold_compile_counter.fetch_add(1u, std::memory_order_relaxed) & 7u) == 7u) {
		uint32_t done = s_warmup_purges_done.load(std::memory_order_acquire);
		while (done < kMaxWarmupPurges) {
			if (s_warmup_purges_done.compare_exchange_weak(done, done + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
				RenderingDeviceDriver::scudo_purge_register_callback(&_android_purge_scudo_now);
				if (!RenderingDeviceDriver::scudo_purge_defer_record_if_active()) {
					_android_purge_scudo_now();
				}
				break;
			}
		}
	}
}
static uint64_t _vulkan_respv_shader_bytes(const respv::Shader &p_shader) {
	return uint64_t(p_shader.inlinedSpirvWords.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.instructions.capacity()) * sizeof(respv::Instruction) +
			uint64_t(p_shader.instructionAdjacentListIndices.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.instructionInDegrees.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.instructionOutDegrees.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.instructionOrder.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.blocks.capacity()) * sizeof(respv::Block) +
			uint64_t(p_shader.blockPreOrderIndices.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.blockPostOrderIndices.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.functions.capacity()) * sizeof(respv::Function) +
			uint64_t(p_shader.variableOrder.capacity()) * sizeof(uint32_t) +
			uint64_t(p_shader.results.capacity()) * sizeof(respv::Result) +
			uint64_t(p_shader.specializations.capacity()) * sizeof(respv::Specialization) +
			uint64_t(p_shader.decorations.capacity()) * sizeof(respv::Decoration) +
			uint64_t(p_shader.phis.capacity()) * sizeof(respv::Phi) +
			uint64_t(p_shader.loopHeaders.capacity()) * sizeof(respv::LoopHeader) +
			uint64_t(p_shader.listNodes.capacity()) * sizeof(respv::ListNode);
}
#endif

uint32_t vulkan_resolve_max_descriptor_sets_per_pool(uint32_t p_configured, bool p_is_mobile) {
	constexpr uint32_t kMinDescriptorSetsPerPool = 256u;
	(void)p_is_mobile;
	return MAX<uint32_t>(p_configured, kMinDescriptorSetsPerPool);
}

#include <thirdparty/misc/smolv.h>

#if defined(SWAPPY_FRAME_PACING_ENABLED)
#include "platform/android/java_godot_wrapper.h"
#include "platform/android/os_android.h"
#include "platform/android/thread_jandroid.h"

#include <thirdparty/swappy-frame-pacing/swappyVk.h>
#endif

#define ARRAY_SIZE(a) std_size(a)

// Disable raytracing support on macOS and iOS due to MoltenVK limitations.
#if !(defined(MACOS_ENABLED) || defined(IOS_ENABLED))
#define VULKAN_RAYTRACING_ENABLED 1
#else
#define VULKAN_RAYTRACING_ENABLED 0
#endif

#define PRINT_NATIVE_COMMANDS 0

// Enable the use of re-spirv for optimizing shaders after applying specialization constants.
#define RESPV_ENABLED 1

// Only enable function inlining for re-spirv when dealing with a shader that uses specialization constants.
#define RESPV_ONLY_INLINE_SHADERS_WITH_SPEC_CONSTANTS 1

// Print additional information about every shader optimized with re-spirv.
#define RESPV_VERBOSE 0

// Disable dead code elimination when using re-spirv.
#define RESPV_DONT_REMOVE_DEAD_CODE 0

// Record numerous statistics about pipeline creation such as time and shader sizes. When combined with enabling
// and disabling re-spirv, this can be used to measure its effects.
#define RECORD_PIPELINE_STATISTICS 0

#if RECORD_PIPELINE_STATISTICS
#include "core/io/file_access.h"
#define RECORD_PIPELINE_STATISTICS_PATH "./pipelines.csv"
#endif

#define POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_LOCK \
	if (powervr_rogue_shader_crash_workaround_mutex) { \
		powervr_rogue_shader_crash_workaround_mutex->lock(); \
	}

#define POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_UNLOCK \
	if (powervr_rogue_shader_crash_workaround_mutex) { \
		powervr_rogue_shader_crash_workaround_mutex->unlock(); \
	}

/*****************/
/**** GENERIC ****/
/*****************/

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
static const uint32_t BREADCRUMB_BUFFER_ENTRIES = 512u;
#endif

static const uint32_t MAX_DYNAMIC_BUFFERS = 8u; // Minimum guaranteed by Vulkan.

static const VkFormat RD_TO_VK_FORMAT[RDD::DATA_FORMAT_MAX] = {
	VK_FORMAT_R4G4_UNORM_PACK8,
	VK_FORMAT_R4G4B4A4_UNORM_PACK16,
	VK_FORMAT_B4G4R4A4_UNORM_PACK16,
	VK_FORMAT_R5G6B5_UNORM_PACK16,
	VK_FORMAT_B5G6R5_UNORM_PACK16,
	VK_FORMAT_R5G5B5A1_UNORM_PACK16,
	VK_FORMAT_B5G5R5A1_UNORM_PACK16,
	VK_FORMAT_A1R5G5B5_UNORM_PACK16,
	VK_FORMAT_R8_UNORM,
	VK_FORMAT_R8_SNORM,
	VK_FORMAT_R8_USCALED,
	VK_FORMAT_R8_SSCALED,
	VK_FORMAT_R8_UINT,
	VK_FORMAT_R8_SINT,
	VK_FORMAT_R8_SRGB,
	VK_FORMAT_R8G8_UNORM,
	VK_FORMAT_R8G8_SNORM,
	VK_FORMAT_R8G8_USCALED,
	VK_FORMAT_R8G8_SSCALED,
	VK_FORMAT_R8G8_UINT,
	VK_FORMAT_R8G8_SINT,
	VK_FORMAT_R8G8_SRGB,
	VK_FORMAT_R8G8B8_UNORM,
	VK_FORMAT_R8G8B8_SNORM,
	VK_FORMAT_R8G8B8_USCALED,
	VK_FORMAT_R8G8B8_SSCALED,
	VK_FORMAT_R8G8B8_UINT,
	VK_FORMAT_R8G8B8_SINT,
	VK_FORMAT_R8G8B8_SRGB,
	VK_FORMAT_B8G8R8_UNORM,
	VK_FORMAT_B8G8R8_SNORM,
	VK_FORMAT_B8G8R8_USCALED,
	VK_FORMAT_B8G8R8_SSCALED,
	VK_FORMAT_B8G8R8_UINT,
	VK_FORMAT_B8G8R8_SINT,
	VK_FORMAT_B8G8R8_SRGB,
	VK_FORMAT_R8G8B8A8_UNORM,
	VK_FORMAT_R8G8B8A8_SNORM,
	VK_FORMAT_R8G8B8A8_USCALED,
	VK_FORMAT_R8G8B8A8_SSCALED,
	VK_FORMAT_R8G8B8A8_UINT,
	VK_FORMAT_R8G8B8A8_SINT,
	VK_FORMAT_R8G8B8A8_SRGB,
	VK_FORMAT_B8G8R8A8_UNORM,
	VK_FORMAT_B8G8R8A8_SNORM,
	VK_FORMAT_B8G8R8A8_USCALED,
	VK_FORMAT_B8G8R8A8_SSCALED,
	VK_FORMAT_B8G8R8A8_UINT,
	VK_FORMAT_B8G8R8A8_SINT,
	VK_FORMAT_B8G8R8A8_SRGB,
	VK_FORMAT_A8B8G8R8_UNORM_PACK32,
	VK_FORMAT_A8B8G8R8_SNORM_PACK32,
	VK_FORMAT_A8B8G8R8_USCALED_PACK32,
	VK_FORMAT_A8B8G8R8_SSCALED_PACK32,
	VK_FORMAT_A8B8G8R8_UINT_PACK32,
	VK_FORMAT_A8B8G8R8_SINT_PACK32,
	VK_FORMAT_A8B8G8R8_SRGB_PACK32,
	VK_FORMAT_A2R10G10B10_UNORM_PACK32,
	VK_FORMAT_A2R10G10B10_SNORM_PACK32,
	VK_FORMAT_A2R10G10B10_USCALED_PACK32,
	VK_FORMAT_A2R10G10B10_SSCALED_PACK32,
	VK_FORMAT_A2R10G10B10_UINT_PACK32,
	VK_FORMAT_A2R10G10B10_SINT_PACK32,
	VK_FORMAT_A2B10G10R10_UNORM_PACK32,
	VK_FORMAT_A2B10G10R10_SNORM_PACK32,
	VK_FORMAT_A2B10G10R10_USCALED_PACK32,
	VK_FORMAT_A2B10G10R10_SSCALED_PACK32,
	VK_FORMAT_A2B10G10R10_UINT_PACK32,
	VK_FORMAT_A2B10G10R10_SINT_PACK32,
	VK_FORMAT_R16_UNORM,
	VK_FORMAT_R16_SNORM,
	VK_FORMAT_R16_USCALED,
	VK_FORMAT_R16_SSCALED,
	VK_FORMAT_R16_UINT,
	VK_FORMAT_R16_SINT,
	VK_FORMAT_R16_SFLOAT,
	VK_FORMAT_R16G16_UNORM,
	VK_FORMAT_R16G16_SNORM,
	VK_FORMAT_R16G16_USCALED,
	VK_FORMAT_R16G16_SSCALED,
	VK_FORMAT_R16G16_UINT,
	VK_FORMAT_R16G16_SINT,
	VK_FORMAT_R16G16_SFLOAT,
	VK_FORMAT_R16G16B16_UNORM,
	VK_FORMAT_R16G16B16_SNORM,
	VK_FORMAT_R16G16B16_USCALED,
	VK_FORMAT_R16G16B16_SSCALED,
	VK_FORMAT_R16G16B16_UINT,
	VK_FORMAT_R16G16B16_SINT,
	VK_FORMAT_R16G16B16_SFLOAT,
	VK_FORMAT_R16G16B16A16_UNORM,
	VK_FORMAT_R16G16B16A16_SNORM,
	VK_FORMAT_R16G16B16A16_USCALED,
	VK_FORMAT_R16G16B16A16_SSCALED,
	VK_FORMAT_R16G16B16A16_UINT,
	VK_FORMAT_R16G16B16A16_SINT,
	VK_FORMAT_R16G16B16A16_SFLOAT,
	VK_FORMAT_R32_UINT,
	VK_FORMAT_R32_SINT,
	VK_FORMAT_R32_SFLOAT,
	VK_FORMAT_R32G32_UINT,
	VK_FORMAT_R32G32_SINT,
	VK_FORMAT_R32G32_SFLOAT,
	VK_FORMAT_R32G32B32_UINT,
	VK_FORMAT_R32G32B32_SINT,
	VK_FORMAT_R32G32B32_SFLOAT,
	VK_FORMAT_R32G32B32A32_UINT,
	VK_FORMAT_R32G32B32A32_SINT,
	VK_FORMAT_R32G32B32A32_SFLOAT,
	VK_FORMAT_R64_UINT,
	VK_FORMAT_R64_SINT,
	VK_FORMAT_R64_SFLOAT,
	VK_FORMAT_R64G64_UINT,
	VK_FORMAT_R64G64_SINT,
	VK_FORMAT_R64G64_SFLOAT,
	VK_FORMAT_R64G64B64_UINT,
	VK_FORMAT_R64G64B64_SINT,
	VK_FORMAT_R64G64B64_SFLOAT,
	VK_FORMAT_R64G64B64A64_UINT,
	VK_FORMAT_R64G64B64A64_SINT,
	VK_FORMAT_R64G64B64A64_SFLOAT,
	VK_FORMAT_B10G11R11_UFLOAT_PACK32,
	VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
	VK_FORMAT_D16_UNORM,
	VK_FORMAT_X8_D24_UNORM_PACK32,
	VK_FORMAT_D32_SFLOAT,
	VK_FORMAT_S8_UINT,
	VK_FORMAT_D16_UNORM_S8_UINT,
	VK_FORMAT_D24_UNORM_S8_UINT,
	VK_FORMAT_D32_SFLOAT_S8_UINT,
	VK_FORMAT_BC1_RGB_UNORM_BLOCK,
	VK_FORMAT_BC1_RGB_SRGB_BLOCK,
	VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
	VK_FORMAT_BC1_RGBA_SRGB_BLOCK,
	VK_FORMAT_BC2_UNORM_BLOCK,
	VK_FORMAT_BC2_SRGB_BLOCK,
	VK_FORMAT_BC3_UNORM_BLOCK,
	VK_FORMAT_BC3_SRGB_BLOCK,
	VK_FORMAT_BC4_UNORM_BLOCK,
	VK_FORMAT_BC4_SNORM_BLOCK,
	VK_FORMAT_BC5_UNORM_BLOCK,
	VK_FORMAT_BC5_SNORM_BLOCK,
	VK_FORMAT_BC6H_UFLOAT_BLOCK,
	VK_FORMAT_BC6H_SFLOAT_BLOCK,
	VK_FORMAT_BC7_UNORM_BLOCK,
	VK_FORMAT_BC7_SRGB_BLOCK,
	VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK,
	VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK,
	VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK,
	VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK,
	VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
	VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK,
	VK_FORMAT_EAC_R11_UNORM_BLOCK,
	VK_FORMAT_EAC_R11_SNORM_BLOCK,
	VK_FORMAT_EAC_R11G11_UNORM_BLOCK,
	VK_FORMAT_EAC_R11G11_SNORM_BLOCK,
	VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
	VK_FORMAT_ASTC_4x4_SRGB_BLOCK,
	VK_FORMAT_ASTC_5x4_UNORM_BLOCK,
	VK_FORMAT_ASTC_5x4_SRGB_BLOCK,
	VK_FORMAT_ASTC_5x5_UNORM_BLOCK,
	VK_FORMAT_ASTC_5x5_SRGB_BLOCK,
	VK_FORMAT_ASTC_6x5_UNORM_BLOCK,
	VK_FORMAT_ASTC_6x5_SRGB_BLOCK,
	VK_FORMAT_ASTC_6x6_UNORM_BLOCK,
	VK_FORMAT_ASTC_6x6_SRGB_BLOCK,
	VK_FORMAT_ASTC_8x5_UNORM_BLOCK,
	VK_FORMAT_ASTC_8x5_SRGB_BLOCK,
	VK_FORMAT_ASTC_8x6_UNORM_BLOCK,
	VK_FORMAT_ASTC_8x6_SRGB_BLOCK,
	VK_FORMAT_ASTC_8x8_UNORM_BLOCK,
	VK_FORMAT_ASTC_8x8_SRGB_BLOCK,
	VK_FORMAT_ASTC_10x5_UNORM_BLOCK,
	VK_FORMAT_ASTC_10x5_SRGB_BLOCK,
	VK_FORMAT_ASTC_10x6_UNORM_BLOCK,
	VK_FORMAT_ASTC_10x6_SRGB_BLOCK,
	VK_FORMAT_ASTC_10x8_UNORM_BLOCK,
	VK_FORMAT_ASTC_10x8_SRGB_BLOCK,
	VK_FORMAT_ASTC_10x10_UNORM_BLOCK,
	VK_FORMAT_ASTC_10x10_SRGB_BLOCK,
	VK_FORMAT_ASTC_12x10_UNORM_BLOCK,
	VK_FORMAT_ASTC_12x10_SRGB_BLOCK,
	VK_FORMAT_ASTC_12x12_UNORM_BLOCK,
	VK_FORMAT_ASTC_12x12_SRGB_BLOCK,
	VK_FORMAT_G8B8G8R8_422_UNORM,
	VK_FORMAT_B8G8R8G8_422_UNORM,
	VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM,
	VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
	VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM,
	VK_FORMAT_G8_B8R8_2PLANE_422_UNORM,
	VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM,
	VK_FORMAT_R10X6_UNORM_PACK16,
	VK_FORMAT_R10X6G10X6_UNORM_2PACK16,
	VK_FORMAT_R10X6G10X6B10X6A10X6_UNORM_4PACK16,
	VK_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16,
	VK_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16,
	VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16,
	VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
	VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16,
	VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16,
	VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16,
	VK_FORMAT_R12X4_UNORM_PACK16,
	VK_FORMAT_R12X4G12X4_UNORM_2PACK16,
	VK_FORMAT_R12X4G12X4B12X4A12X4_UNORM_4PACK16,
	VK_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16,
	VK_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16,
	VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16,
	VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16,
	VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16,
	VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16,
	VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16,
	VK_FORMAT_G16B16G16R16_422_UNORM,
	VK_FORMAT_B16G16R16G16_422_UNORM,
	VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM,
	VK_FORMAT_G16_B16R16_2PLANE_420_UNORM,
	VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM,
	VK_FORMAT_G16_B16R16_2PLANE_422_UNORM,
	VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM,
	VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_5x4_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_5x5_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_6x5_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_6x6_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_8x5_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_8x6_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_8x8_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_10x5_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_10x6_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_10x8_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_10x10_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_12x10_SFLOAT_BLOCK,
	VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK,
};

static VkImageLayout RD_TO_VK_LAYOUT[RDD::TEXTURE_LAYOUT_MAX] = {
	VK_IMAGE_LAYOUT_UNDEFINED, // TEXTURE_LAYOUT_UNDEFINED
	VK_IMAGE_LAYOUT_GENERAL, // TEXTURE_LAYOUT_GENERAL
	VK_IMAGE_LAYOUT_GENERAL, // TEXTURE_LAYOUT_STORAGE_OPTIMAL
	VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, // TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, // TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, // TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
	VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, // TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, // TEXTURE_LAYOUT_COPY_SRC_OPTIMAL
	VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, // TEXTURE_LAYOUT_COPY_DST_OPTIMAL
	VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, // TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL
	VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, // TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL
	VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, // TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL
	VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT, // TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL
};

static VkPipelineStageFlags _rd_to_vk_pipeline_stages(BitField<RDD::PipelineStageBits> p_stages) {
	VkPipelineStageFlags vk_flags = 0;
	if (p_stages.has_flag(RDD::PIPELINE_STAGE_COPY_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_RESOLVE_BIT)) {
		// Transfer has been split into copy and resolve bits. Clear them and merge them into one bit.
		vk_flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
		p_stages.clear_flag(RDD::PIPELINE_STAGE_COPY_BIT);
		p_stages.clear_flag(RDD::PIPELINE_STAGE_RESOLVE_BIT);
	}

	if (p_stages.has_flag(RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT)) {
		// Vulkan should never use this as API_TRAIT_CLEAR_RESOURCES_WITH_VIEWS is not specified.
		// Therefore, storage is never cleared with an explicit command.
		p_stages.clear_flag(RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT);
	}

	// The rest of the flags have compatible numeric values with Vulkan.
	return VkPipelineStageFlags(p_stages) | vk_flags;
}

static VkAccessFlags _rd_to_vk_access_flags(BitField<RDD::BarrierAccessBits> p_access) {
	VkAccessFlags vk_flags = 0;
	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_READ_BIT) || p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_READ_BIT)) {
		vk_flags |= VK_ACCESS_TRANSFER_READ_BIT;
		p_access.clear_flag(RDD::BARRIER_ACCESS_COPY_READ_BIT);
		p_access.clear_flag(RDD::BARRIER_ACCESS_RESOLVE_READ_BIT);
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_WRITE_BIT) || p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT)) {
		vk_flags |= VK_ACCESS_TRANSFER_WRITE_BIT;
		p_access.clear_flag(RDD::BARRIER_ACCESS_COPY_WRITE_BIT);
		p_access.clear_flag(RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT);
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_STORAGE_CLEAR_BIT)) {
		// Vulkan should never use this as API_TRAIT_CLEAR_RESOURCES_WITH_VIEWS is not specified.
		// Therefore, storage is never cleared with an explicit command.
		p_access.clear_flag(RDD::BARRIER_ACCESS_STORAGE_CLEAR_BIT);
	}

	// The rest of the flags have compatible numeric values with Vulkan.
	return VkAccessFlags(p_access) | vk_flags;
}

// RDD::CompareOperator == VkCompareOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_NEVER, VK_COMPARE_OP_NEVER));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_LESS, VK_COMPARE_OP_LESS));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_EQUAL, VK_COMPARE_OP_EQUAL));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_NOT_EQUAL));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_ALWAYS, VK_COMPARE_OP_ALWAYS));

static_assert(ARRAYS_COMPATIBLE_FIELDWISE(Rect2i, VkRect2D));

uint32_t RenderingDeviceDriverVulkan::SubgroupCapabilities::supported_stages_flags_rd() const {
	uint32_t flags = 0;

	if (supported_stages & VK_SHADER_STAGE_VERTEX_BIT) {
		flags += SHADER_STAGE_VERTEX_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) {
		flags += SHADER_STAGE_TESSELATION_CONTROL_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) {
		flags += SHADER_STAGE_TESSELATION_EVALUATION_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_GEOMETRY_BIT) {
		// FIXME: Add shader stage geometry bit.
	}
	if (supported_stages & VK_SHADER_STAGE_FRAGMENT_BIT) {
		flags += SHADER_STAGE_FRAGMENT_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_COMPUTE_BIT) {
		flags += SHADER_STAGE_COMPUTE_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_RAYGEN_BIT_KHR) {
		flags += SHADER_STAGE_RAYGEN_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_ANY_HIT_BIT_KHR) {
		flags += SHADER_STAGE_ANY_HIT_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR) {
		flags += SHADER_STAGE_CLOSEST_HIT_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_MISS_BIT_KHR) {
		flags += SHADER_STAGE_MISS_BIT;
	}
	if (supported_stages & VK_SHADER_STAGE_INTERSECTION_BIT_KHR) {
		flags += SHADER_STAGE_INTERSECTION_BIT;
	}

	return flags;
}

String RenderingDeviceDriverVulkan::SubgroupCapabilities::supported_stages_desc() const {
	String res;

	if (supported_stages & VK_SHADER_STAGE_VERTEX_BIT) {
		res += ", STAGE_VERTEX";
	}
	if (supported_stages & VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) {
		res += ", STAGE_TESSELLATION_CONTROL";
	}
	if (supported_stages & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) {
		res += ", STAGE_TESSELLATION_EVALUATION";
	}
	if (supported_stages & VK_SHADER_STAGE_GEOMETRY_BIT) {
		res += ", STAGE_GEOMETRY";
	}
	if (supported_stages & VK_SHADER_STAGE_FRAGMENT_BIT) {
		res += ", STAGE_FRAGMENT";
	}
	if (supported_stages & VK_SHADER_STAGE_COMPUTE_BIT) {
		res += ", STAGE_COMPUTE";
	}

	// These are not defined on Android GRMBL.
	if (supported_stages & 0x00000100 /* VK_SHADER_STAGE_RAYGEN_BIT_KHR */) {
		res += ", STAGE_RAYGEN_KHR";
	}
	if (supported_stages & 0x00000200 /* VK_SHADER_STAGE_ANY_HIT_BIT_KHR */) {
		res += ", STAGE_ANY_HIT_KHR";
	}
	if (supported_stages & 0x00000400 /* VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR */) {
		res += ", STAGE_CLOSEST_HIT_KHR";
	}
	if (supported_stages & 0x00000800 /* VK_SHADER_STAGE_MISS_BIT_KHR */) {
		res += ", STAGE_MISS_KHR";
	}
	if (supported_stages & 0x00001000 /* VK_SHADER_STAGE_INTERSECTION_BIT_KHR */) {
		res += ", STAGE_INTERSECTION_KHR";
	}
	if (supported_stages & 0x00002000 /* VK_SHADER_STAGE_CALLABLE_BIT_KHR */) {
		res += ", STAGE_CALLABLE_KHR";
	}
	if (supported_stages & 0x00000040 /* VK_SHADER_STAGE_TASK_BIT_NV */) {
		res += ", STAGE_TASK_NV";
	}
	if (supported_stages & 0x00000080 /* VK_SHADER_STAGE_MESH_BIT_NV */) {
		res += ", STAGE_MESH_NV";
	}

	return res.substr(2); // Remove first ", ".
}

uint32_t RenderingDeviceDriverVulkan::SubgroupCapabilities::supported_operations_flags_rd() const {
	uint32_t flags = 0;

	if (supported_operations & VK_SUBGROUP_FEATURE_BASIC_BIT) {
		flags += SUBGROUP_BASIC_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_VOTE_BIT) {
		flags += SUBGROUP_VOTE_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) {
		flags += SUBGROUP_ARITHMETIC_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_BALLOT_BIT) {
		flags += SUBGROUP_BALLOT_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) {
		flags += SUBGROUP_SHUFFLE_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT) {
		flags += SUBGROUP_SHUFFLE_RELATIVE_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT) {
		flags += SUBGROUP_CLUSTERED_BIT;
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_QUAD_BIT) {
		flags += SUBGROUP_QUAD_BIT;
	}

	return flags;
}

String RenderingDeviceDriverVulkan::SubgroupCapabilities::supported_operations_desc() const {
	String res;

	if (supported_operations & VK_SUBGROUP_FEATURE_BASIC_BIT) {
		res += ", FEATURE_BASIC";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_VOTE_BIT) {
		res += ", FEATURE_VOTE";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) {
		res += ", FEATURE_ARITHMETIC";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_BALLOT_BIT) {
		res += ", FEATURE_BALLOT";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) {
		res += ", FEATURE_SHUFFLE";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT) {
		res += ", FEATURE_SHUFFLE_RELATIVE";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT) {
		res += ", FEATURE_CLUSTERED";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_QUAD_BIT) {
		res += ", FEATURE_QUAD";
	}
	if (supported_operations & VK_SUBGROUP_FEATURE_PARTITIONED_BIT_NV) {
		res += ", FEATURE_PARTITIONED_NV";
	}

	return res.substr(2); // Remove first ", ".
}

/*****************/
/**** GENERIC ****/
/*****************/

void RenderingDeviceDriverVulkan::_register_requested_device_extension(const CharString &p_extension_name, bool p_required) {
	ERR_FAIL_COND(requested_device_extensions.has(p_extension_name));
	requested_device_extensions[p_extension_name] = p_required;
}

Error RenderingDeviceDriverVulkan::_initialize_device_extensions() {
	enabled_device_extension_names.clear();

	_register_requested_device_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME, true);
	_register_requested_device_extension(VK_EXT_HDR_METADATA_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_MULTIVIEW_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_EXT_FRAGMENT_DENSITY_MAP_2_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_QCOM_FRAGMENT_DENSITY_MAP_OFFSET_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_16BIT_STORAGE_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_MAINTENANCE_2_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_MAINTENANCE_4_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, false);
	if (context_driver->functions_get().GetPhysicalDeviceProperties2 != nullptr || context_driver->functions_get().GetPhysicalDeviceProperties2KHR != nullptr) {
		// VK_EXT_memory_budget requires VK_KHR_get_physical_device_properties2 (VUID-vkCreateDevice-ppEnabledExtensionNames-01387).
		_register_requested_device_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, false);
	}
	_register_requested_device_extension(VK_EXT_ASTC_DECODE_MODE_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, false);
#if VULKAN_RAYTRACING_ENABLED
	_register_requested_device_extension(VK_KHR_RAY_QUERY_EXTENSION_NAME, false);
#endif
	_register_requested_device_extension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_NV_RAY_TRACING_VALIDATION_EXTENSION_NAME, false);
	_register_requested_device_extension(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, false);

	// We don't actually use this extension, but some runtime components on some platforms
	// can and will fill the validation layers with useless info otherwise if not enabled.
	_register_requested_device_extension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, false);

	if (Engine::get_singleton()->is_generate_spirv_debug_info_enabled()) {
		_register_requested_device_extension(VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME, true);
	}

#if defined(VK_TRACK_DEVICE_MEMORY)
	if (Engine::get_singleton()->is_extra_gpu_memory_tracking_enabled()) {
		_register_requested_device_extension(VK_EXT_DEVICE_MEMORY_REPORT_EXTENSION_NAME, false);
	}
#endif
	_register_requested_device_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME, false);

	{
		// Debug marker extensions.
		// Should be last element in the array.
#ifdef DEV_ENABLED
		bool want_debug_markers = true;
#else
		bool want_debug_markers = OS::get_singleton()->is_stdout_verbose();
#endif
		if (want_debug_markers) {
			_register_requested_device_extension(VK_EXT_DEBUG_MARKER_EXTENSION_NAME, false);
		}
	}

	_register_requested_device_extension(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME, false);

	uint32_t device_extension_count = 0;
	VkResult err = vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &device_extension_count, nullptr);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan device extension count (VkResult error %d).", err));
	ERR_FAIL_COND_V_MSG(device_extension_count == 0, ERR_CANT_CREATE, "Couldn't find any Vulkan device extensions. Do you have a compatible Vulkan installable client driver (ICD) installed?");

	TightLocalVector<VkExtensionProperties> device_extensions;
	device_extensions.resize(device_extension_count);
	err = vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &device_extension_count, device_extensions.ptr());
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan device extension properties (VkResult error %d).", err));

#if defined(SWAPPY_FRAME_PACING_ENABLED)
	// Enable extensions requested by Swappy if supported by the physical device.
	if (swappy_frame_pacer_enable) {
		uint32_t swappy_required_extensions_count = 0;
		SwappyVk_determineDeviceExtensions(physical_device, device_extension_count, device_extensions.ptr(), &swappy_required_extensions_count, nullptr);

		if (swappy_required_extensions_count > 0 && swappy_required_extensions_count <= device_extension_count) {
			char **swappy_required_extensions = (char **)malloc(swappy_required_extensions_count * sizeof(char *));
			char *pRequiredExtensionsData = (char *)malloc(swappy_required_extensions_count * (VK_MAX_EXTENSION_NAME_SIZE + 1));
			for (uint32_t i = 0; i < swappy_required_extensions_count; i++) {
				swappy_required_extensions[i] = &pRequiredExtensionsData[i * (VK_MAX_EXTENSION_NAME_SIZE + 1)];
			}
			SwappyVk_determineDeviceExtensions(physical_device, device_extension_count,
					device_extensions.ptr(), &swappy_required_extensions_count, swappy_required_extensions);

			String enabled_swappy_exts;
			for (uint32_t i = 0; i < swappy_required_extensions_count; i++) {
				CharString extension_name(swappy_required_extensions[i]);
				bool supported = false;
				for (uint32_t j = 0; j < device_extension_count; j++) {
					if (strcmp(device_extensions[j].extensionName, extension_name.get_data()) == 0) {
						supported = true;
						break;
					}
				}
				if (supported) {
					enabled_device_extension_names.insert(extension_name);
					if (!enabled_swappy_exts.is_empty()) {
						enabled_swappy_exts += ",";
					}
					enabled_swappy_exts += String::utf8(extension_name.get_data());
				}
			}
			static std::atomic<bool> s_logged_swappy_exts{ false };
			if (!s_logged_swappy_exts.load(std::memory_order_relaxed) &&
					!s_logged_swappy_exts.exchange(true, std::memory_order_relaxed)) {
				const String swappy_msg = vformat("[SWAPPY_VK] mode=%d requested=%d enabled=[%s]",
						int64_t(swappy_mode), int64_t(swappy_required_extensions_count), enabled_swappy_exts);
#ifdef ANDROID_ENABLED
				__android_log_print(ANDROID_LOG_INFO, "godot", "%s", swappy_msg.utf8().get_data());
#endif
				print_line(swappy_msg);
			}

			free(pRequiredExtensionsData);
			free(swappy_required_extensions);
		}
	}
#endif

#ifdef DEV_ENABLED
	for (uint32_t i = 0; i < device_extension_count; i++) {
		print_verbose(String("Vulkan: Found device extension ") + String::utf8(device_extensions[i].extensionName));
	}
#endif

	// Enable all extensions that are supported and requested.
	for (uint32_t i = 0; i < device_extension_count; i++) {
		CharString extension_name(device_extensions[i].extensionName);
		if (requested_device_extensions.has(extension_name)) {
			enabled_device_extension_names.insert(extension_name);
		}
	}

	// Now check our requested extensions.
	for (KeyValue<CharString, bool> &requested_extension : requested_device_extensions) {
		if (!enabled_device_extension_names.has(requested_extension.key)) {
			if (requested_extension.value) {
				ERR_FAIL_V_MSG(ERR_BUG, String("Required Vulkan device extension ") + String::utf8(requested_extension.key) + String(" not found."));
			} else {
				print_verbose(String("Optional Vulkan device extension ") + String::utf8(requested_extension.key) + String(" not found"));
			}
		}
	}

	return OK;
}

void RenderingDeviceDriverVulkan::_check_driver_workarounds(const VkPhysicalDeviceProperties &p_device_properties, const VkPhysicalDeviceDriverPropertiesKHR *p_driver_properties) {
	// Workaround a driver bug on Adreno 5XX GPUs that causes a crash when
	// there are empty descriptor set layouts placed between non-empty ones.
	adreno_5xx_empty_descriptor_set_layout_workaround =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			p_device_properties.deviceID >= 0x5000000 &&
			p_device_properties.deviceID < 0x6000000;

	// Workaround for the Adreno 6XX family of devices.
	//
	// There's a known issue with the Vulkan driver in this family of devices where it'll crash if a dynamic state for drawing is
	// used in a command buffer before a dispatch call is issued. As both dynamic scissor and viewport are basic requirements for
	// the engine to not bake this state into the PSO, the only known way to fix this issue is to reset the command buffer entirely.
	//
	// As the render graph has no built in limitations of whether it'll issue compute work before anything needs to draw on the
	// frame, and there's no guarantee that compute work will never be dependent on rasterization in the future, this workaround
	// will end recording on the current command buffer any time a compute list is encountered after a draw list was executed.
	// A new command buffer will be created afterwards and the appropriate synchronization primitives will be inserted.
	//
	// Executing this workaround has the added cost of synchronization between all the command buffers that are created as well as
	// all the individual submissions. This performance hit is accepted for the sake of being able to support these devices without
	// limiting the design of the renderer.
	//
	// This bug was fixed in driver version 512.503.0, so we only enabled it on devices older than this.
	//
	driver_workarounds.avoid_compute_after_draw =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			p_device_properties.deviceID >= 0x6000000 && // Adreno 6xx
			p_device_properties.driverVersion < VK_MAKE_VERSION(512, 503, 0) &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Workaround for Qualcomm Adreno 8xx (observed on Adreno 830, driver 512.800.73):
	// When full-resolution raster passes (Main 3D + TSR + Publish) precede compute work
	// and a subsequent full-resolution raster pass (TonemapMobile -> RGBA8 render target)
	// in the same command buffer, Adreno 830 can corrupt an 8x4 macrotile band during GMEM
	// store. Splitting the command buffer on compute->draw transitions isolates post-compute
	// rasterization into a fresh command buffer synchronized via semaphore.
	driver_workarounds.avoid_draw_after_compute =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			p_device_properties.deviceID >= 0x44000000 && // Adreno 8xx
			p_device_properties.deviceID < 0x45000000 &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Don't print pipeline compilation errors on Adreno 660, as they are expected to happen on this device with ubershaders.
	// Unhandled error cases will still pop up elsewhere in RD. (eg. when attempting to bind an invalid pipeline.)
	driver_workarounds.dont_print_on_render_pipeline_creation_failure =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			p_device_properties.deviceID == 0x6060001 && // Adreno 660
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Workaround a driver bug on Adreno 730 GPUs that keeps leaking memory on each call to vkResetDescriptorPool.
	// Which eventually run out of memory. In such case we should not be using linear allocated pools.
	// Bug introduced in driver 512.597.0 and fixed in 512.671.0. Confirmed by Qualcomm.
	if (linear_descriptor_pools_enabled) {
		const uint32_t reset_descriptor_pool_broken_driver_begin = VK_MAKE_VERSION(512u, 597u, 0u);
		const uint32_t reset_descriptor_pool_fixed_driver_begin = VK_MAKE_VERSION(512u, 671u, 0u);
		const bool adreno_reset_pool_bug =
				p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
				p_device_properties.driverVersion >= reset_descriptor_pool_broken_driver_begin &&
				p_device_properties.driverVersion < reset_descriptor_pool_fixed_driver_begin;
		if (adreno_reset_pool_bug) {
			linear_descriptor_pools_enabled = false;
		}
	}

	if (p_driver_properties != nullptr) {
		// Workaround for Adreno drivers where ubershaders with a lot of constant literals crash the compiler.
		driver_workarounds.disable_ubershaders =
				p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
				strstr(p_driver_properties->driverInfo, "Compiler Version: EV031.32.02.") != nullptr;
	}

	// Workaround for a bug in NVIDIA drivers where submitting a render pass with no bound pipeline and an attachment using the "Don't Care" store operation causes a crash.
	driver_workarounds.avoid_store_op_dont_care_in_draw_list_with_no_bound_pipeline = (p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_NVIDIA);

	// Workaround for shader compilers ("libufwriter.so") in PowerVR Rogue GPUs (and some B-Series BXM-8-256) where creating shader modules or pipelines concurrently causes a crash.
	if (p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_IMGTEC && (strstr(p_device_properties.deviceName, "Rogue") != nullptr || strstr(p_device_properties.deviceName, "BXM-8-256") != nullptr)) {
		powervr_rogue_shader_crash_workaround_mutex = memnew(BinaryMutex); // Non-null mutex pointer enables the workaround.
	}
	// Workaround a shader compiler bug on Qualcomm Adreno 7xx/8xx GPUs (e.g. Adreno 730 QCC, Adreno 830 QCC)
	// where re-spirv's eager function inlining and synthetic OpLoopMerge wrappers inflate fragment
	// shader CFGs (2100+ basic blocks, 116+ loops in ange_unified tile lighting and forward passes),
	// causing QCC to drop hardware synchronization barriers on Adreno 8xx (8x4/8x8 wavefront corruption)
	// and suffer catastrophic DRAM register spilling + miscompilation on Adreno 7xx (100+ ms water pass).
	// Passing raw SPIR-V with native VkSpecializationInfo avoids the bug, cuts instruction count by ~44%,
	// and dramatically raises ALU occupancy across both Adreno 7xx and 8xx.
	adreno_8xx_disable_respv_workaround =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			((p_device_properties.deviceID >= 0x43000000u && p_device_properties.deviceID < 0x45000000u) ||
					strstr(p_device_properties.deviceName, "Adreno (TM) 7") != nullptr ||
					strstr(p_device_properties.deviceName, "Adreno (TM) 8") != nullptr) &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Workaround for Qualcomm proprietary Adreno Vulkan drivers (observed on Adreno 830,
	// driver 0800.73.1 / QCC E031.47.18.50): probing VkPipelineCache with
	// VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT on a cache miss causes the
	// driver to log misleading "AdrenoVK-0: Shader compilation failed / Failed to link shaders /
	// Pipeline create failed" errors for every cold pipeline (hundreds on first boot) and
	// incurs redundant driver entry before the immediately following compile succeeds.
	adreno_disable_pipeline_cache_control_probe =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Workaround for Qualcomm proprietary Adreno Vulkan QCC compiler bug (observed on Adreno 830,
	// driver 0800.73.1 / QCC E031.47.18.50): shaders computing both signed integer division (/) and
	// remainder (%) on clamped 32-bit signed integers (int / ivecN) in vertex or fragment stages
	// leave an unlowered LLVM `sdiv i32` instruction that fails backend instruction selection and
	// aborts vkCreateGraphicsPipelines with VkResult -13 (VK_ERROR_UNKNOWN).
	driver_workarounds.avoid_signed_int_div_mod =
			p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr;

	// Workaround for Qualcomm Adreno proprietary Vulkan/KGSL command-buffer barrier/dispatch cliff:
	// Adreno 740 hits severe KGSL submission/CP stalls when a single VkCommandBuffer accumulates
	// too many compute barriers/dispatches (~60-115 barriers). Splitting at level and intra-level
	// compute-list boundaries once a CB reaches 48 barriers keeps normal frames (<= 30 barriers)
	// at 0 splits while unlocking full Adreno 740 Turbo DVFS & zero >100ms hitches on 52-88 VFX
	// stress scenes. Supports optional ANGE_VFX_ADRENO_MAX_BARRIERS env override for A/B tuning.
	if (p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM &&
			strstr(p_device_properties.deviceName, "Turnip") == nullptr) {
		uint32_t max_barriers = 48u;
		{
			const NativeDrainDiagnostic::EnvironmentValue env("ANGE_VFX_ADRENO_MAX_BARRIERS");
			if (env.get()) {
				const int parsed = atoi(env.get());
				if (parsed >= 0) {
					max_barriers = uint32_t(parsed);
				}
			}
		}
		driver_workarounds.max_barriers_per_command_buffer = max_barriers;

		uint32_t max_dispatches = 256u;
		{
			const NativeDrainDiagnostic::EnvironmentValue env("ANGE_VFX_ADRENO_MAX_DISPATCHES");
			if (env.get()) {
				const int parsed = atoi(env.get());
				if (parsed >= 0) {
					max_dispatches = uint32_t(parsed);
				}
			}
		}
		driver_workarounds.max_dispatches_per_command_buffer = max_dispatches;

		bool split_comp_gfx = true;
		{
			const NativeDrainDiagnostic::EnvironmentValue env("ANGE_VFX_ADRENO_SPLIT_COMP_GFX");
			if (env.get()) {
				split_comp_gfx = (atoi(env.get()) != 0);
			}
		}
		{
			const NativeDrainDiagnostic::EnvironmentValue env("ANGE_VK_SPLIT_COMPUTE_BEFORE_GFX");
			if (env.get()) {
				split_comp_gfx = (atoi(env.get()) != 0);
			}
		}
		driver_workarounds.split_compute_before_graphics = split_comp_gfx;
	} else if (p_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_ARM) {
		// Split compute/StatusRing gather into CB 0 before graphics/present CB 1 on ARM Mali
		// so ResidentWave fences retire on Frame N+1 independently of swapchain present.
		bool split_comp_gfx = true;
		{
			const NativeDrainDiagnostic::EnvironmentValue env("ANGE_VK_SPLIT_COMPUTE_BEFORE_GFX");
			if (env.get()) {
				split_comp_gfx = (atoi(env.get()) != 0);
			}
		}
		driver_workarounds.split_compute_before_graphics = split_comp_gfx;
	}
}

static PFN_vkGetPhysicalDeviceFeatures2 _get_physical_device_features2_fn(uint32_t p_device_api_version, const RenderingContextDriverVulkan::Functions &p_functions) {
	if (p_device_api_version >= VK_API_VERSION_1_1 && p_functions.GetPhysicalDeviceFeatures2 != nullptr) {
		return p_functions.GetPhysicalDeviceFeatures2;
	}
	return p_functions.GetPhysicalDeviceFeatures2KHR;
}

static PFN_vkGetPhysicalDeviceProperties2 _get_physical_device_properties2_fn(uint32_t p_device_api_version, const RenderingContextDriverVulkan::Functions &p_functions) {
	if (p_device_api_version >= VK_API_VERSION_1_1 && p_functions.GetPhysicalDeviceProperties2 != nullptr) {
		return p_functions.GetPhysicalDeviceProperties2;
	}
	return p_functions.GetPhysicalDeviceProperties2KHR;
}

static PFN_vkGetBufferDeviceAddress _get_buffer_device_address_fn(
		VkDevice p_device,
		uint32_t p_device_api_version,
		bool p_has_khr_buffer_device_address,
		const RenderingContextDriverVulkan::Functions &p_functions) {
	// Android libvulkan.so (Vulkan 1.1+ loader) can return a non-null trampoline for Vulkan 1.2
	// core vkGetBufferDeviceAddress even on a Vulkan 1.1 physical device (e.g. Adreno 730,
	// Vulkan 1.1.128), whose driver dispatch table slot is NULL -> SIGSEGV at pc=0x0.
	// Strictly gate core 1.2 symbol resolution on physical_device_properties.apiVersion >= 1.2;
	// on Vulkan 1.0/1.1 devices, ONLY resolve/use vkGetBufferDeviceAddressKHR when the
	// VK_KHR_buffer_device_address device extension is enabled.
	const bool has_core_1_2 = p_device_api_version >= VK_API_VERSION_1_2;
	if (p_device != VK_NULL_HANDLE && p_functions.GetDeviceProcAddr != nullptr) {
		if (has_core_1_2) {
			PFN_vkGetBufferDeviceAddress fn = PFN_vkGetBufferDeviceAddress(p_functions.GetDeviceProcAddr(p_device, "vkGetBufferDeviceAddress"));
			if (fn != nullptr) {
				return fn;
			}
		}
		if (p_has_khr_buffer_device_address) {
			PFN_vkGetBufferDeviceAddress fn = PFN_vkGetBufferDeviceAddress(p_functions.GetDeviceProcAddr(p_device, "vkGetBufferDeviceAddressKHR"));
			if (fn != nullptr) {
				return fn;
			}
		}
	}
#ifdef USE_VOLK
	if (has_core_1_2 && vkGetBufferDeviceAddress != nullptr) {
		return vkGetBufferDeviceAddress;
	}
	if (p_has_khr_buffer_device_address && vkGetBufferDeviceAddressKHR != nullptr) {
		return vkGetBufferDeviceAddressKHR;
	}
	return nullptr;
#else
	if (has_core_1_2) {
		return vkGetBufferDeviceAddress;
	}
	return nullptr;
#endif
}

void RenderingDeviceDriverVulkan::_get_device_properties() {
	// Query Vulkan 1.0 properties first so physical_device_properties.apiVersion is known
	// before choosing Vulkan 1.1 core vs KHR GetPhysicalDeviceProperties2 dispatch.
	vkGetPhysicalDeviceProperties(physical_device, &physical_device_properties);

	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	const PFN_vkGetPhysicalDeviceProperties2 get_props2 = _get_physical_device_properties2_fn(physical_device_properties.apiVersion, functions);

	if (get_props2 != nullptr && enabled_device_extension_names.has(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME)) {
		VkPhysicalDeviceProperties2KHR device_props = {};
		device_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR;

		VkPhysicalDeviceDriverPropertiesKHR driver_props = {};
		driver_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR;
		device_props.pNext = &driver_props;

		get_props2(physical_device, &device_props);
		physical_device_properties = device_props.properties;

		_check_driver_workarounds(physical_device_properties, &driver_props);

	} else {
		_check_driver_workarounds(physical_device_properties, nullptr);
	}
}

Error RenderingDeviceDriverVulkan::_check_device_features() {
	vkGetPhysicalDeviceFeatures(physical_device, &physical_device_features);

	// Check for required features.
	if (!physical_device_features.imageCubeArray || !physical_device_features.independentBlend) {
		String error_string = vformat("Your GPU (%s) does not support the following features which are required to use Vulkan-based renderers in Godot:\n\n", context_device.name);
		if (!physical_device_features.imageCubeArray) {
			error_string += "- No support for image cube arrays.\n";
		}
		if (!physical_device_features.independentBlend) {
			error_string += "- No support for independentBlend.\n";
		}
		error_string += "\nThis is usually a hardware limitation, so updating graphics drivers won't help in most cases.";

#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
		// Android/iOS platform ports currently don't exit themselves when this method returns `ERR_CANT_CREATE`.
		OS::get_singleton()->alert(error_string + "\nClick OK to exit (black screen will be visible).");
#else
		OS::get_singleton()->alert(error_string + "\nClick OK to exit.");
#endif

		return ERR_CANT_CREATE;
	}

	// Opt-in to the features we actually need/use. These can be changed in the future.
	// We do this for multiple reasons:
	//
	//	1. Certain features (like sparse* stuff) cause unnecessary internal driver allocations.
	//	2. Others like shaderStorageImageMultisample are a huge red flag
	//	   (MSAA + Storage is rarely needed).
	//	3. Most features when turned off aren't actually off (we just promise the driver not to use them)
	//	   and it is validation what will complain. This allows us to target a minimum baseline.
	//
	// TODO: Allow the user to override these settings (i.e. turn off more stuff) using profiles
	// so they can target a broad range of HW. For example Mali HW does not have
	// shaderClipDistance/shaderCullDistance; thus validation would complain if such feature is used;
	// allowing them to fix the problem without even owning Mali HW to test on.
	//
	// The excluded features are:
	// - robustBufferAccess (can hamper performance on some hardware)
	// - occlusionQueryPrecise
	// - pipelineStatisticsQuery
	// - shaderStorageImageMultisample (unsupported by Intel Arc, prevents from using MSAA storage accidentally)
	// - shaderResourceResidency
	// - sparseBinding (we don't use sparse features and enabling them cause extra internal allocations inside the Vulkan driver we don't need)
	// - sparseResidencyBuffer
	// - sparseResidencyImage2D
	// - sparseResidencyImage3D
	// - sparseResidency2Samples
	// - sparseResidency4Samples
	// - sparseResidency8Samples
	// - sparseResidency16Samples
	// - sparseResidencyAliased
	// - inheritedQueries

#define VK_DEVICEFEATURE_ENABLE_IF(x) \
	if (physical_device_features.x) { \
		requested_device_features.x = physical_device_features.x; \
	} else \
		((void)0)

	requested_device_features = {};
	VK_DEVICEFEATURE_ENABLE_IF(fullDrawIndexUint32);
	VK_DEVICEFEATURE_ENABLE_IF(imageCubeArray);
	VK_DEVICEFEATURE_ENABLE_IF(independentBlend);
	VK_DEVICEFEATURE_ENABLE_IF(geometryShader);
	VK_DEVICEFEATURE_ENABLE_IF(tessellationShader);
	VK_DEVICEFEATURE_ENABLE_IF(sampleRateShading);
	VK_DEVICEFEATURE_ENABLE_IF(dualSrcBlend);
	VK_DEVICEFEATURE_ENABLE_IF(logicOp);
	VK_DEVICEFEATURE_ENABLE_IF(multiDrawIndirect);
	VK_DEVICEFEATURE_ENABLE_IF(drawIndirectFirstInstance);
	VK_DEVICEFEATURE_ENABLE_IF(depthClamp);
	VK_DEVICEFEATURE_ENABLE_IF(depthBiasClamp);
	VK_DEVICEFEATURE_ENABLE_IF(fillModeNonSolid);
	VK_DEVICEFEATURE_ENABLE_IF(depthBounds);
	VK_DEVICEFEATURE_ENABLE_IF(wideLines);
	VK_DEVICEFEATURE_ENABLE_IF(largePoints);
	VK_DEVICEFEATURE_ENABLE_IF(alphaToOne);
	VK_DEVICEFEATURE_ENABLE_IF(multiViewport);
	VK_DEVICEFEATURE_ENABLE_IF(samplerAnisotropy);
	VK_DEVICEFEATURE_ENABLE_IF(textureCompressionETC2);
	VK_DEVICEFEATURE_ENABLE_IF(textureCompressionASTC_LDR);
	VK_DEVICEFEATURE_ENABLE_IF(textureCompressionBC);
	VK_DEVICEFEATURE_ENABLE_IF(vertexPipelineStoresAndAtomics);
	VK_DEVICEFEATURE_ENABLE_IF(fragmentStoresAndAtomics);
	VK_DEVICEFEATURE_ENABLE_IF(shaderTessellationAndGeometryPointSize);
	VK_DEVICEFEATURE_ENABLE_IF(shaderImageGatherExtended);
	VK_DEVICEFEATURE_ENABLE_IF(shaderStorageImageExtendedFormats);
	VK_DEVICEFEATURE_ENABLE_IF(shaderStorageImageReadWithoutFormat);
	VK_DEVICEFEATURE_ENABLE_IF(shaderStorageImageWriteWithoutFormat);
	VK_DEVICEFEATURE_ENABLE_IF(shaderUniformBufferArrayDynamicIndexing);
	VK_DEVICEFEATURE_ENABLE_IF(shaderSampledImageArrayDynamicIndexing);
	VK_DEVICEFEATURE_ENABLE_IF(shaderStorageBufferArrayDynamicIndexing);
	VK_DEVICEFEATURE_ENABLE_IF(shaderStorageImageArrayDynamicIndexing);
	VK_DEVICEFEATURE_ENABLE_IF(shaderClipDistance);
	VK_DEVICEFEATURE_ENABLE_IF(shaderCullDistance);
	VK_DEVICEFEATURE_ENABLE_IF(shaderFloat64);
	VK_DEVICEFEATURE_ENABLE_IF(shaderInt64);
	VK_DEVICEFEATURE_ENABLE_IF(shaderInt16);
	VK_DEVICEFEATURE_ENABLE_IF(shaderResourceMinLod);
	VK_DEVICEFEATURE_ENABLE_IF(variableMultisampleRate);

	return OK;
}

static uint32_t _align_up(uint32_t size, uint32_t alignment) {
	return (size + (alignment - 1)) & ~(alignment - 1);
}

Error RenderingDeviceDriverVulkan::_check_device_capabilities() {
	// Fill device family and version.
	device_capabilities.device_family = DEVICE_VULKAN;
	device_capabilities.fragment_stores_and_atomics = requested_device_features.fragmentStoresAndAtomics;
	device_capabilities.draw_timestamps = physical_device_properties.limits.timestampComputeAndGraphics;
	device_capabilities.version_major = VK_API_VERSION_MAJOR(physical_device_properties.apiVersion);
	device_capabilities.version_minor = VK_API_VERSION_MINOR(physical_device_properties.apiVersion);

	// Cache extension availability we query often.
	framebuffer_depth_resolve = enabled_device_extension_names.has(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);

	bool use_fdm_offsets = false;
	if (VulkanHooks::get_singleton() != nullptr) {
		use_fdm_offsets = VulkanHooks::get_singleton()->use_fragment_density_offsets();
	}

	// References:
	// https://www.khronos.org/registry/vulkan/specs/1.2-extensions/man/html/VK_KHR_multiview.html
	// https://www.khronos.org/blog/vulkan-subgroup-tutorial
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	const PFN_vkGetPhysicalDeviceFeatures2 get_features2 = _get_physical_device_features2_fn(physical_device_properties.apiVersion, functions);
	const PFN_vkGetPhysicalDeviceProperties2 get_props2 = _get_physical_device_properties2_fn(physical_device_properties.apiVersion, functions);
	if (get_features2 != nullptr) {
		// We must check that the corresponding extension is present before assuming a feature as enabled.
		// See also: https://github.com/godotengine/godot/issues/65409

		void *next_features = nullptr;
		VkPhysicalDeviceVulkan12Features device_features_vk_1_2 = {};
		VkPhysicalDeviceShaderFloat16Int8FeaturesKHR shader_features = {};
		VkPhysicalDeviceBufferDeviceAddressFeaturesKHR buffer_device_address_features = {};
		VkPhysicalDeviceVulkanMemoryModelFeaturesKHR vulkan_memory_model_features = {};
		VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr_features = {};
		VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdm_features = {};
		VkPhysicalDeviceFragmentDensityMapOffsetFeaturesQCOM fdmo_features_qcom = {};
		VkPhysicalDevice16BitStorageFeaturesKHR storage_feature = {};
		VkPhysicalDeviceMultiviewFeatures multiview_features = {};
		VkPhysicalDevicePipelineCreationCacheControlFeatures pipeline_cache_control_features = {};
		VkPhysicalDeviceRayQueryFeaturesKHR ray_query_features = {};
		VkPhysicalDeviceSubgroupSizeControlFeatures subgroup_size_control_features = {};
		VkPhysicalDeviceMaintenance4Features maintenance_4_features = {};
		VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration_structure_features = {};
		VkPhysicalDeviceRayTracingPipelineFeaturesKHR raytracing_pipeline_features = {};
		VkPhysicalDeviceSynchronization2FeaturesKHR sync_2_features = {};
		VkPhysicalDeviceRayTracingValidationFeaturesNV raytracing_validation_features = {};

		const bool use_1_2_features = physical_device_properties.apiVersion >= VK_API_VERSION_1_2;
		if (use_1_2_features) {
			device_features_vk_1_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
			device_features_vk_1_2.pNext = next_features;
			next_features = &device_features_vk_1_2;
		} else {
			if (enabled_device_extension_names.has(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
				shader_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR;
				shader_features.pNext = next_features;
				next_features = &shader_features;
			}
			if (enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
				buffer_device_address_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR;
				buffer_device_address_features.pNext = next_features;
				next_features = &buffer_device_address_features;
			}
			if (enabled_device_extension_names.has(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME)) {
				vulkan_memory_model_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES_KHR;
				vulkan_memory_model_features.pNext = next_features;
				next_features = &vulkan_memory_model_features;
			}
		}

		if (enabled_device_extension_names.has(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME)) {
			fsr_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR;
			fsr_features.pNext = next_features;
			next_features = &fsr_features;
		}

		if (enabled_device_extension_names.has(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME)) {
			fdm_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT;
			fdm_features.pNext = next_features;
			next_features = &fdm_features;
		}

		if (use_fdm_offsets && enabled_device_extension_names.has(VK_QCOM_FRAGMENT_DENSITY_MAP_OFFSET_EXTENSION_NAME)) {
			fdmo_features_qcom.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_OFFSET_FEATURES_QCOM;
			fdmo_features_qcom.pNext = next_features;
			next_features = &fdmo_features_qcom;
		}

		if (enabled_device_extension_names.has(VK_KHR_16BIT_STORAGE_EXTENSION_NAME)) {
			storage_feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES_KHR;
			storage_feature.pNext = next_features;
			next_features = &storage_feature;
		}

		if (enabled_device_extension_names.has(VK_KHR_MULTIVIEW_EXTENSION_NAME)) {
			multiview_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
			multiview_features.pNext = next_features;
			next_features = &multiview_features;
		}

		if (enabled_device_extension_names.has(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME)) {
			pipeline_cache_control_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES;
			pipeline_cache_control_features.pNext = next_features;
			next_features = &pipeline_cache_control_features;
		}

		if (enabled_device_extension_names.has(VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
			ray_query_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
			ray_query_features.pNext = next_features;
			next_features = &ray_query_features;
		}

		// Godot creates VkInstance with app_info.apiVersion <= VK_API_VERSION_1_2, so query
		// standalone extension feature structs (never VkPhysicalDeviceVulkan13Features) to
		// satisfy VUID-VkPhysicalDeviceFeatures2-pNext-pNext and VUID-06532 on all drivers.
		if (enabled_device_extension_names.has(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
			subgroup_size_control_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
			subgroup_size_control_features.pNext = next_features;
			next_features = &subgroup_size_control_features;
		}

		if (enabled_device_extension_names.has(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) {
			maintenance_4_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES;
			maintenance_4_features.pNext = next_features;
			next_features = &maintenance_4_features;
		}

		if (enabled_device_extension_names.has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
			acceleration_structure_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
			acceleration_structure_features.pNext = next_features;
			next_features = &acceleration_structure_features;
		}

		if (enabled_device_extension_names.has(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
			raytracing_pipeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
			raytracing_pipeline_features.pNext = next_features;
			next_features = &raytracing_pipeline_features;
		}

		if (enabled_device_extension_names.has(VK_NV_RAY_TRACING_VALIDATION_EXTENSION_NAME)) {
			raytracing_validation_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_VALIDATION_FEATURES_NV;
			raytracing_validation_features.pNext = next_features;
			next_features = &raytracing_validation_features;
		}

		if (enabled_device_extension_names.has(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
			sync_2_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
			sync_2_features.pNext = next_features;
			next_features = &sync_2_features;
		}

		VkPhysicalDeviceFeatures2 device_features_2 = {};
		device_features_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
		device_features_2.pNext = next_features;
		get_features2(physical_device, &device_features_2);

		if (use_1_2_features) {
#ifdef MACOS_ENABLED
			ERR_FAIL_COND_V_MSG(!device_features_vk_1_2.shaderSampledImageArrayNonUniformIndexing, ERR_CANT_CREATE, "Your GPU doesn't support shaderSampledImageArrayNonUniformIndexing which is required to use the Vulkan-based renderers in Godot.");
#endif
			if (enabled_device_extension_names.has(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
				shader_capabilities.shader_float16_is_supported = device_features_vk_1_2.shaderFloat16;
				shader_capabilities.shader_int8_is_supported = device_features_vk_1_2.shaderInt8;
			}
			// bufferDeviceAddress is core in Vulkan 1.2+; do not gate it on the 1.1 KHR extension string.
			buffer_device_address_support = device_features_vk_1_2.bufferDeviceAddress;
			if (enabled_device_extension_names.has(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME)) {
				vulkan_memory_model_support = device_features_vk_1_2.vulkanMemoryModel;
				vulkan_memory_model_device_scope_support = device_features_vk_1_2.vulkanMemoryModelDeviceScope;
			}
		} else {
			if (enabled_device_extension_names.has(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
				shader_capabilities.shader_float16_is_supported = shader_features.shaderFloat16;
				shader_capabilities.shader_int8_is_supported = shader_features.shaderInt8;
			}
			if (enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
				buffer_device_address_support = buffer_device_address_features.bufferDeviceAddress;
			}
			if (enabled_device_extension_names.has(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME)) {
				vulkan_memory_model_support = vulkan_memory_model_features.vulkanMemoryModel;
				vulkan_memory_model_device_scope_support = vulkan_memory_model_features.vulkanMemoryModelDeviceScope;
			}
		}

		if (enabled_device_extension_names.has(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME)) {
			fsr_capabilities.pipeline_supported = fsr_features.pipelineFragmentShadingRate;
			fsr_capabilities.primitive_supported = fsr_features.primitiveFragmentShadingRate;
			fsr_capabilities.attachment_supported = fsr_features.attachmentFragmentShadingRate;
		}

		if (enabled_device_extension_names.has(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME)) {
			fdm_capabilities.attachment_supported = fdm_features.fragmentDensityMap;
			fdm_capabilities.dynamic_attachment_supported = fdm_features.fragmentDensityMapDynamic;
			fdm_capabilities.non_subsampled_images_supported = fdm_features.fragmentDensityMapNonSubsampledImages;
		}

		if (enabled_device_extension_names.has(VK_QCOM_FRAGMENT_DENSITY_MAP_OFFSET_EXTENSION_NAME)) {
			fdm_capabilities.offset_supported = fdmo_features_qcom.fragmentDensityMapOffset;
		}

		// Multiple VRS techniques can't co-exist during the existence of one device, so we must
		// choose one at creation time and only report one of them as available.
		_choose_vrs_capabilities();

		if (enabled_device_extension_names.has(VK_KHR_MULTIVIEW_EXTENSION_NAME)) {
			multiview_capabilities.is_supported = multiview_features.multiview;
			multiview_capabilities.geometry_shader_is_supported = multiview_features.multiviewGeometryShader;
			multiview_capabilities.tessellation_shader_is_supported = multiview_features.multiviewTessellationShader;
		}

		if (enabled_device_extension_names.has(VK_KHR_16BIT_STORAGE_EXTENSION_NAME)) {
			storage_buffer_capabilities.storage_buffer_16_bit_access_is_supported = storage_feature.storageBuffer16BitAccess;
			storage_buffer_capabilities.uniform_and_storage_buffer_16_bit_access_is_supported = storage_feature.uniformAndStorageBuffer16BitAccess;
			storage_buffer_capabilities.storage_push_constant_16_is_supported = storage_feature.storagePushConstant16;
			storage_buffer_capabilities.storage_input_output_16 = storage_feature.storageInputOutput16;
		}

		if (enabled_device_extension_names.has(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME)) {
			pipeline_cache_control_support = pipeline_cache_control_features.pipelineCreationCacheControl && !adreno_disable_pipeline_cache_control_probe;
		}

		if (enabled_device_extension_names.has(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
			subgroup_capabilities.size_control_is_supported = subgroup_size_control_features.subgroupSizeControl;
			subgroup_capabilities.compute_full_subgroups_is_supported = subgroup_size_control_features.computeFullSubgroups;
		}

		if (enabled_device_extension_names.has(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) {
			maintenance_4_support = maintenance_4_features.maintenance4;
		}

		if (enabled_device_extension_names.has(VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
			device_fault_support = true;
		}
#if defined(VK_TRACK_DEVICE_MEMORY)
		if (enabled_device_extension_names.has(VK_EXT_DEVICE_MEMORY_REPORT_EXTENSION_NAME)) {
			device_memory_report_support = true;
		}
#endif

		if (enabled_device_extension_names.has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
			acceleration_structure_capabilities.acceleration_structure_support = acceleration_structure_features.accelerationStructure;
		}
		if (enabled_device_extension_names.has(VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
			ray_query_support = ray_query_features.rayQuery;
		}

		if (enabled_device_extension_names.has(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
			raytracing_capabilities.raytracing_pipeline_support = raytracing_pipeline_features.rayTracingPipeline;
			raytracing_capabilities.validation = raytracing_validation_features.rayTracingValidation;
		}
	}

	if (get_props2 != nullptr) {
		void *next_properties = nullptr;
		VkPhysicalDeviceFragmentShadingRatePropertiesKHR fsr_properties = {};
		VkPhysicalDeviceFragmentDensityMapPropertiesEXT fdm_properties = {};
		VkPhysicalDeviceFragmentDensityMapOffsetPropertiesQCOM fdmo_properties = {};
		VkPhysicalDeviceMultiviewProperties multiview_properties = {};
		VkPhysicalDeviceSubgroupProperties subgroup_properties = {};
		VkPhysicalDeviceSubgroupSizeControlProperties subgroup_size_control_properties = {};
		VkPhysicalDeviceAccelerationStructurePropertiesKHR acceleration_structure_properties = {};
		VkPhysicalDeviceRayTracingPipelinePropertiesKHR raytracing_properties = {};
		VkPhysicalDeviceProperties2 physical_device_properties_2 = {};

		const bool use_1_1_properties = physical_device_properties.apiVersion >= VK_API_VERSION_1_1;
		if (use_1_1_properties) {
			subgroup_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
			subgroup_properties.pNext = next_properties;
			next_properties = &subgroup_properties;

			if (subgroup_capabilities.size_control_is_supported) {
				subgroup_size_control_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
				subgroup_size_control_properties.pNext = next_properties;
				next_properties = &subgroup_size_control_properties;
			}
		}

		if (multiview_capabilities.is_supported) {
			multiview_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES;
			multiview_properties.pNext = next_properties;
			next_properties = &multiview_properties;
		}

		if (fsr_capabilities.attachment_supported) {
			fsr_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR;
			fsr_properties.pNext = next_properties;
			next_properties = &fsr_properties;
		}

		if (fdm_capabilities.attachment_supported) {
			fdm_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_PROPERTIES_EXT;
			fdm_properties.pNext = next_properties;
			next_properties = &fdm_properties;
		}

		if (fdm_capabilities.offset_supported) {
			fdmo_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_OFFSET_PROPERTIES_QCOM;
			fdmo_properties.pNext = next_properties;
			next_properties = &fdmo_properties;
		}

		if (acceleration_structure_capabilities.acceleration_structure_support) {
			acceleration_structure_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
			acceleration_structure_properties.pNext = next_properties;
			next_properties = &acceleration_structure_properties;
		}

		if (raytracing_capabilities.raytracing_pipeline_support) {
			raytracing_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
			raytracing_properties.pNext = next_properties;
			next_properties = &raytracing_properties;
		}

		physical_device_properties_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		physical_device_properties_2.pNext = next_properties;
		get_props2(physical_device, &physical_device_properties_2);

		subgroup_capabilities.size = subgroup_properties.subgroupSize;
		subgroup_capabilities.min_size = subgroup_properties.subgroupSize;
		subgroup_capabilities.max_size = subgroup_properties.subgroupSize;
		subgroup_capabilities.supported_stages = subgroup_properties.supportedStages;
		subgroup_capabilities.supported_operations = subgroup_properties.supportedOperations;

		// Note: quadOperationsInAllStages will be true if:
		// - supportedStages has VK_SHADER_STAGE_ALL_GRAPHICS + VK_SHADER_STAGE_COMPUTE_BIT.
		// - supportedOperations has VK_SUBGROUP_FEATURE_QUAD_BIT.
		subgroup_capabilities.quad_operations_in_all_stages = subgroup_properties.quadOperationsInAllStages;

		if (subgroup_capabilities.size_control_is_supported && (subgroup_size_control_properties.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
			subgroup_capabilities.required_size_compute_supported = true;
			subgroup_capabilities.min_size = subgroup_size_control_properties.minSubgroupSize;
			subgroup_capabilities.max_size = subgroup_size_control_properties.maxSubgroupSize;
			subgroup_capabilities.max_compute_workgroup_subgroups = subgroup_size_control_properties.maxComputeWorkgroupSubgroups;
		}

		if (fsr_capabilities.pipeline_supported || fsr_capabilities.primitive_supported || fsr_capabilities.attachment_supported) {
			print_verbose("- Vulkan Fragment Shading Rate supported:");
			if (fsr_capabilities.pipeline_supported) {
				print_verbose("  Pipeline fragment shading rate");
			}
			if (fsr_capabilities.primitive_supported) {
				print_verbose("  Primitive fragment shading rate");
			}
			if (fsr_capabilities.attachment_supported) {
				// TODO: Expose these somehow to the end user.
				fsr_capabilities.min_texel_size.x = fsr_properties.minFragmentShadingRateAttachmentTexelSize.width;
				fsr_capabilities.min_texel_size.y = fsr_properties.minFragmentShadingRateAttachmentTexelSize.height;
				fsr_capabilities.max_texel_size.x = fsr_properties.maxFragmentShadingRateAttachmentTexelSize.width;
				fsr_capabilities.max_texel_size.y = fsr_properties.maxFragmentShadingRateAttachmentTexelSize.height;
				fsr_capabilities.max_fragment_size.x = fsr_properties.maxFragmentSize.width; // either 4 or 8
				fsr_capabilities.max_fragment_size.y = fsr_properties.maxFragmentSize.height; // generally the same as width

				print_verbose(String("  Attachment fragment shading rate") +
						String(", min texel size: (") + itos(fsr_capabilities.min_texel_size.x) + String(", ") + itos(fsr_capabilities.min_texel_size.y) + String(")") +
						String(", max texel size: (") + itos(fsr_capabilities.max_texel_size.x) + String(", ") + itos(fsr_capabilities.max_texel_size.y) + String(")") +
						String(", max fragment size: (") + itos(fsr_capabilities.max_fragment_size.x) + String(", ") + itos(fsr_capabilities.max_fragment_size.y) + String(")"));
			}

		} else {
			print_verbose("- Vulkan Variable Rate Shading not supported");
		}

		if (fdm_capabilities.attachment_supported || fdm_capabilities.dynamic_attachment_supported || fdm_capabilities.non_subsampled_images_supported) {
			fdm_capabilities.min_texel_size.x = fdm_properties.minFragmentDensityTexelSize.width;
			fdm_capabilities.min_texel_size.y = fdm_properties.minFragmentDensityTexelSize.height;
			fdm_capabilities.max_texel_size.x = fdm_properties.maxFragmentDensityTexelSize.width;
			fdm_capabilities.max_texel_size.y = fdm_properties.maxFragmentDensityTexelSize.height;
			fdm_capabilities.invocations_supported = fdm_properties.fragmentDensityInvocations;

			print_verbose(String("- Vulkan Fragment Density Map supported") +
					String(", min texel size: (") + itos(fdm_capabilities.min_texel_size.x) + String(", ") + itos(fdm_capabilities.min_texel_size.y) + String(")") +
					String(", max texel size: (") + itos(fdm_capabilities.max_texel_size.x) + String(", ") + itos(fdm_capabilities.max_texel_size.y) + String(")"));

			if (fdm_capabilities.dynamic_attachment_supported) {
				print_verbose("  - dynamic fragment density map supported");
			}

			if (fdm_capabilities.non_subsampled_images_supported) {
				print_verbose("  - non-subsampled images supported");
			}
		} else {
			print_verbose("- Vulkan Fragment Density Map not supported");
		}

		if (fdm_capabilities.offset_supported) {
			print_verbose("- Vulkan Fragment Density Map Offset supported");

			fdm_capabilities.offset_granularity.x = fdmo_properties.fragmentDensityOffsetGranularity.width;
			fdm_capabilities.offset_granularity.y = fdmo_properties.fragmentDensityOffsetGranularity.height;

			print_verbose(vformat("  Offset granularity: (%d, %d)", fdm_capabilities.offset_granularity.x, fdm_capabilities.offset_granularity.y));
		} else if (use_fdm_offsets) {
			print_verbose("- Vulkan Fragment Density Map Offset not supported");
		}

		if (multiview_capabilities.is_supported) {
			multiview_capabilities.max_view_count = multiview_properties.maxMultiviewViewCount;
			multiview_capabilities.max_instance_count = multiview_properties.maxMultiviewInstanceIndex;

			print_verbose("- Vulkan multiview supported:");
			print_verbose("  max view count: " + itos(multiview_capabilities.max_view_count));
			print_verbose("  max instances: " + itos(multiview_capabilities.max_instance_count));
		} else {
			print_verbose("- Vulkan multiview not supported");
		}

		print_verbose("- Vulkan subgroup:");
		print_verbose("  size: " + itos(subgroup_capabilities.size));
		print_verbose("  min size: " + itos(subgroup_capabilities.min_size));
		print_verbose("  max size: " + itos(subgroup_capabilities.max_size));
		print_verbose("  stages: " + subgroup_capabilities.supported_stages_desc());
		print_verbose("  supported ops: " + subgroup_capabilities.supported_operations_desc());
		if (subgroup_capabilities.quad_operations_in_all_stages) {
			print_verbose("  quad operations in all stages");
		}

		if (acceleration_structure_capabilities.acceleration_structure_support) {
			print_verbose("- Vulkan Acceleration Structure supported");
			acceleration_structure_capabilities.min_acceleration_structure_scratch_offset_alignment = acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment;
			print_verbose("  min acceleration structure scratch offset alignment: " + itos(acceleration_structure_capabilities.min_acceleration_structure_scratch_offset_alignment));
		} else {
			print_verbose("- Vulkan Acceleration Structure not supported");
		}

		if (raytracing_capabilities.raytracing_pipeline_support) {
			raytracing_capabilities.shader_group_handle_size = raytracing_properties.shaderGroupHandleSize;
			raytracing_capabilities.shader_group_handle_alignment = raytracing_properties.shaderGroupHandleAlignment;
			raytracing_capabilities.shader_group_handle_size_aligned = _align_up(raytracing_capabilities.shader_group_handle_size, raytracing_capabilities.shader_group_handle_alignment);
			raytracing_capabilities.shader_group_base_alignment = raytracing_properties.shaderGroupBaseAlignment;

			print_verbose("- Vulkan Raytracing supported");
			print_verbose("  shader group handle size: " + itos(raytracing_capabilities.shader_group_handle_size));
			print_verbose("  shader group handle alignment: " + itos(raytracing_capabilities.shader_group_handle_alignment));
			print_verbose("  shader group handle size aligned: " + itos(raytracing_capabilities.shader_group_handle_size_aligned));
			print_verbose("  shader group base alignment: " + itos(raytracing_capabilities.shader_group_base_alignment));
		} else {
			print_verbose("- Vulkan Raytracing not supported");
		}
	}

	return OK;
}

void RenderingDeviceDriverVulkan::_choose_vrs_capabilities() {
	bool prefer_fdm_on_qualcomm = physical_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM;
	if (fdm_capabilities.attachment_supported && (!fsr_capabilities.attachment_supported || prefer_fdm_on_qualcomm)) {
		// If available, we prefer using fragment density maps on Qualcomm as they adjust tile distribution when using
		// this technique. Performance as a result is higher than when using fragment shading rate.
		fsr_capabilities = FragmentShadingRateCapabilities();
	} else if (fsr_capabilities.attachment_supported) {
		// Disable any possibility of fragment density maps being used.
		fdm_capabilities = FragmentDensityMapCapabilities();
	} else {
		// Do not report or enable any VRS capabilities if attachment is not supported.
		fsr_capabilities = FragmentShadingRateCapabilities();
		fdm_capabilities = FragmentDensityMapCapabilities();
	}
}

Error RenderingDeviceDriverVulkan::_add_queue_create_info(LocalVector<VkDeviceQueueCreateInfo> &r_queue_create_info) {
	uint32_t queue_family_count = queue_family_properties.size();
	queue_families.resize(queue_family_count);

	VkQueueFlags queue_flags_mask = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
	const uint32_t max_queue_count_per_family = 1;
	static const float queue_priorities[max_queue_count_per_family] = {};
	for (uint32_t i = 0; i < queue_family_count; i++) {
		if ((queue_family_properties[i].queueFlags & queue_flags_mask) == 0) {
			// We ignore creating queues in families that don't support any of the operations we require.
			continue;
		}

		VkDeviceQueueCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		create_info.queueFamilyIndex = i;
		create_info.queueCount = MIN(queue_family_properties[i].queueCount, max_queue_count_per_family);
		create_info.pQueuePriorities = queue_priorities;
		r_queue_create_info.push_back(create_info);

		// Prepare the vectors where the queues will be filled out.
		queue_families[i].resize(create_info.queueCount);
	}

	return OK;
}

Error RenderingDeviceDriverVulkan::_initialize_device(const LocalVector<VkDeviceQueueCreateInfo> &p_queue_create_info) {
	TightLocalVector<const char *> enabled_extension_names;
	enabled_extension_names.reserve(enabled_device_extension_names.size());
	for (const CharString &extension_name : enabled_device_extension_names) {
		enabled_extension_names.push_back(extension_name.ptr());
	}

	void *create_info_next = nullptr;
	VkPhysicalDeviceShaderFloat16Int8FeaturesKHR shader_features = {};
	if (enabled_device_extension_names.has(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) || physical_device_properties.apiVersion >= VK_API_VERSION_1_2) {
		shader_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR;
		shader_features.pNext = create_info_next;
		shader_features.shaderFloat16 = shader_capabilities.shader_float16_is_supported;
		shader_features.shaderInt8 = shader_capabilities.shader_int8_is_supported;
		create_info_next = &shader_features;
	}

	VkPhysicalDeviceBufferDeviceAddressFeaturesKHR buffer_device_address_features = {};
	if (buffer_device_address_support) {
		buffer_device_address_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR;
		buffer_device_address_features.pNext = create_info_next;
		buffer_device_address_features.bufferDeviceAddress = buffer_device_address_support;
		create_info_next = &buffer_device_address_features;
	}

	VkPhysicalDeviceVulkanMemoryModelFeaturesKHR vulkan_memory_model_features = {};
	if (vulkan_memory_model_support && vulkan_memory_model_device_scope_support) {
		vulkan_memory_model_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES_KHR;
		vulkan_memory_model_features.pNext = create_info_next;
		vulkan_memory_model_features.vulkanMemoryModel = vulkan_memory_model_support;
		vulkan_memory_model_features.vulkanMemoryModelDeviceScope = vulkan_memory_model_device_scope_support;
		create_info_next = &vulkan_memory_model_features;
	}

	VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr_features = {};
	if (fsr_capabilities.pipeline_supported || fsr_capabilities.primitive_supported || fsr_capabilities.attachment_supported) {
		fsr_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR;
		fsr_features.pNext = create_info_next;
		fsr_features.pipelineFragmentShadingRate = fsr_capabilities.pipeline_supported;
		fsr_features.primitiveFragmentShadingRate = fsr_capabilities.primitive_supported;
		fsr_features.attachmentFragmentShadingRate = fsr_capabilities.attachment_supported;
		create_info_next = &fsr_features;
	}

	VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdm_features = {};
	if (fdm_capabilities.attachment_supported || fdm_capabilities.dynamic_attachment_supported || fdm_capabilities.non_subsampled_images_supported) {
		fdm_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT;
		fdm_features.pNext = create_info_next;
		fdm_features.fragmentDensityMap = fdm_capabilities.attachment_supported;
		fdm_features.fragmentDensityMapDynamic = fdm_capabilities.dynamic_attachment_supported;
		fdm_features.fragmentDensityMapNonSubsampledImages = fdm_capabilities.non_subsampled_images_supported;
		create_info_next = &fdm_features;
	}

	VkPhysicalDeviceFragmentDensityMapOffsetFeaturesQCOM fdm_offset_features = {};
	if (fdm_capabilities.offset_supported) {
		fdm_offset_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_OFFSET_FEATURES_QCOM;
		fdm_offset_features.pNext = create_info_next;
		fdm_offset_features.fragmentDensityMapOffset = VK_TRUE;
		create_info_next = &fdm_offset_features;
	}

	VkPhysicalDevicePipelineCreationCacheControlFeatures pipeline_cache_control_features = {};
	if (pipeline_cache_control_support) {
		pipeline_cache_control_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES;
		pipeline_cache_control_features.pNext = create_info_next;
		pipeline_cache_control_features.pipelineCreationCacheControl = pipeline_cache_control_support;
		create_info_next = &pipeline_cache_control_features;
	}

	VkPhysicalDeviceSubgroupSizeControlFeatures subgroup_size_control_features = {};
	if (subgroup_capabilities.size_control_is_supported || subgroup_capabilities.compute_full_subgroups_is_supported) {
		subgroup_size_control_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
		subgroup_size_control_features.pNext = create_info_next;
		subgroup_size_control_features.subgroupSizeControl = subgroup_capabilities.size_control_is_supported;
		subgroup_size_control_features.computeFullSubgroups = subgroup_capabilities.compute_full_subgroups_is_supported;
		create_info_next = &subgroup_size_control_features;
	}

	VkPhysicalDeviceMaintenance4Features maintenance_4_features = {};
	if (maintenance_4_support) {
		maintenance_4_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES;
		maintenance_4_features.pNext = create_info_next;
		maintenance_4_features.maintenance4 = VK_TRUE;
		create_info_next = &maintenance_4_features;
	}

	VkPhysicalDeviceFaultFeaturesEXT device_fault_features = {};
	if (device_fault_support) {
		device_fault_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
		device_fault_features.pNext = create_info_next;
		create_info_next = &device_fault_features;
	}

#if defined(VK_TRACK_DEVICE_MEMORY)
	VkDeviceDeviceMemoryReportCreateInfoEXT memory_report_info = {};
	if (device_memory_report_support) {
		memory_report_info.sType = VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT;
		memory_report_info.pfnUserCallback = RenderingContextDriverVulkan::memory_report_callback;
		memory_report_info.pNext = create_info_next;
		memory_report_info.flags = 0;
		memory_report_info.pUserData = this;

		create_info_next = &memory_report_info;
	}
#endif

	VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration_structure_features = {};
	if (acceleration_structure_capabilities.acceleration_structure_support) {
		acceleration_structure_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
		acceleration_structure_features.pNext = create_info_next;
		acceleration_structure_features.accelerationStructure = acceleration_structure_capabilities.acceleration_structure_support;
		create_info_next = &acceleration_structure_features;
	}

	VkPhysicalDeviceRayQueryFeaturesKHR ray_query_features = {};
	if (ray_query_support) {
		ray_query_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
		ray_query_features.pNext = create_info_next;
		ray_query_features.rayQuery = VK_TRUE;
		create_info_next = &ray_query_features;
	}

	VkPhysicalDeviceRayTracingPipelineFeaturesKHR raytracing_pipeline_features = {};
	if (raytracing_capabilities.raytracing_pipeline_support) {
		raytracing_pipeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
		raytracing_pipeline_features.pNext = create_info_next;
		raytracing_pipeline_features.rayTracingPipeline = raytracing_capabilities.raytracing_pipeline_support;
		create_info_next = &raytracing_pipeline_features;
	}

	VkPhysicalDeviceRayTracingValidationFeaturesNV raytracing_validation_features = {};
	if (raytracing_capabilities.validation) {
		raytracing_validation_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_VALIDATION_FEATURES_NV;
		raytracing_validation_features.pNext = create_info_next;
		raytracing_validation_features.rayTracingValidation = raytracing_capabilities.validation;
		create_info_next = &raytracing_validation_features;
	}

	VkPhysicalDeviceVulkan11Features vulkan_1_1_features = {};
	VkPhysicalDevice16BitStorageFeaturesKHR storage_features = {};
	VkPhysicalDeviceMultiviewFeatures multiview_features = {};
	const bool enable_1_2_features = physical_device_properties.apiVersion >= VK_API_VERSION_1_2;
	if (enable_1_2_features) {
		// In Vulkan 1.2 and newer we use a newer struct to enable various features.
		vulkan_1_1_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
		vulkan_1_1_features.pNext = create_info_next;
		vulkan_1_1_features.storageBuffer16BitAccess = storage_buffer_capabilities.storage_buffer_16_bit_access_is_supported;
		vulkan_1_1_features.uniformAndStorageBuffer16BitAccess = storage_buffer_capabilities.uniform_and_storage_buffer_16_bit_access_is_supported;
		vulkan_1_1_features.storagePushConstant16 = storage_buffer_capabilities.storage_push_constant_16_is_supported;
		vulkan_1_1_features.storageInputOutput16 = storage_buffer_capabilities.storage_input_output_16;
		vulkan_1_1_features.multiview = multiview_capabilities.is_supported;
		vulkan_1_1_features.multiviewGeometryShader = multiview_capabilities.geometry_shader_is_supported;
		vulkan_1_1_features.multiviewTessellationShader = multiview_capabilities.tessellation_shader_is_supported;
		vulkan_1_1_features.variablePointersStorageBuffer = 0;
		vulkan_1_1_features.variablePointers = 0;
		vulkan_1_1_features.protectedMemory = 0;
		vulkan_1_1_features.samplerYcbcrConversion = 0;
		vulkan_1_1_features.shaderDrawParameters = 0;
		create_info_next = &vulkan_1_1_features;
	} else {
		// On Vulkan 1.0 and 1.1 we use our older structs to initialize these features.
		storage_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES_KHR;
		storage_features.pNext = create_info_next;
		storage_features.storageBuffer16BitAccess = storage_buffer_capabilities.storage_buffer_16_bit_access_is_supported;
		storage_features.uniformAndStorageBuffer16BitAccess = storage_buffer_capabilities.uniform_and_storage_buffer_16_bit_access_is_supported;
		storage_features.storagePushConstant16 = storage_buffer_capabilities.storage_push_constant_16_is_supported;
		storage_features.storageInputOutput16 = storage_buffer_capabilities.storage_input_output_16;
		create_info_next = &storage_features;

		const bool enable_1_1_features = physical_device_properties.apiVersion >= VK_API_VERSION_1_1;
		if (enable_1_1_features) {
			multiview_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
			multiview_features.pNext = create_info_next;
			multiview_features.multiview = multiview_capabilities.is_supported;
			multiview_features.multiviewGeometryShader = multiview_capabilities.geometry_shader_is_supported;
			multiview_features.multiviewTessellationShader = multiview_capabilities.tessellation_shader_is_supported;
			create_info_next = &multiview_features;
		}
	}

	VkDeviceCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	create_info.pNext = create_info_next;
	create_info.queueCreateInfoCount = p_queue_create_info.size();
	create_info.pQueueCreateInfos = p_queue_create_info.ptr();
	create_info.enabledExtensionCount = enabled_extension_names.size();
	create_info.ppEnabledExtensionNames = enabled_extension_names.ptr();
	create_info.pEnabledFeatures = &requested_device_features;

	if (VulkanHooks::get_singleton() != nullptr) {
		bool device_created = VulkanHooks::get_singleton()->create_vulkan_device(&create_info, &vk_device);
		ERR_FAIL_COND_V_MSG(!device_created, ERR_CANT_CREATE, "Couldn't create a Vulkan device through the VulkanHooks singleton.");
	} else {
		VkResult err = vkCreateDevice(physical_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DEVICE), &vk_device);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't create Vulkan device (VkResult error %d).", err));
	}

	uint32_t observation_queue = 0;
	for (uint32_t i = 0; i < queue_families.size(); i++) {
		for (uint32_t j = 0; j < queue_families[i].size(); j++) {
			ERR_FAIL_COND_V(observation_queue == UINT32_MAX, ERR_UNAVAILABLE);
			queue_families[i][j].observation_index = ++observation_queue;
			vkGetDeviceQueue(vk_device, i, j, &queue_families[i][j].queue);
		}
	}

	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (functions.GetDeviceProcAddr != nullptr) {
		device_functions.CreateSwapchainKHR = PFN_vkCreateSwapchainKHR(functions.GetDeviceProcAddr(vk_device, "vkCreateSwapchainKHR"));
		device_functions.DestroySwapchainKHR = PFN_vkDestroySwapchainKHR(functions.GetDeviceProcAddr(vk_device, "vkDestroySwapchainKHR"));
		device_functions.GetSwapchainImagesKHR = PFN_vkGetSwapchainImagesKHR(functions.GetDeviceProcAddr(vk_device, "vkGetSwapchainImagesKHR"));
		device_functions.AcquireNextImageKHR = PFN_vkAcquireNextImageKHR(functions.GetDeviceProcAddr(vk_device, "vkAcquireNextImageKHR"));
		device_functions.QueuePresentKHR = PFN_vkQueuePresentKHR(functions.GetDeviceProcAddr(vk_device, "vkQueuePresentKHR"));

		if (enabled_device_extension_names.has(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME)) {
			device_functions.CreateRenderPass2KHR = PFN_vkCreateRenderPass2KHR(functions.GetDeviceProcAddr(vk_device, "vkCreateRenderPass2KHR"));
			device_functions.EndRenderPass2KHR = PFN_vkCmdEndRenderPass2KHR(functions.GetDeviceProcAddr(vk_device, "vkCmdEndRenderPass2KHR"));
		}
		if (enable_1_2_features) {
			if (!device_functions.CreateRenderPass2KHR) {
				device_functions.CreateRenderPass2KHR = PFN_vkCreateRenderPass2KHR(functions.GetDeviceProcAddr(vk_device, "vkCreateRenderPass2"));
			}
			if (!device_functions.EndRenderPass2KHR) {
				device_functions.EndRenderPass2KHR = PFN_vkCmdEndRenderPass2KHR(functions.GetDeviceProcAddr(vk_device, "vkCmdEndRenderPass2"));
			}
		}

		// Vulkan 1.2 core / VK_KHR_draw_indirect_count: strictly gate core 1.2 symbols on
		// physical_device_properties.apiVersion >= 1.2 so Vulkan 1.0/1.1 devices never invoke
		// a NULL 1.2 dispatch slot through Android libvulkan.so's loader trampoline.
		if (enable_1_2_features) {
			device_functions.CmdDrawIndirectCount = PFN_vkCmdDrawIndirectCount(functions.GetDeviceProcAddr(vk_device, "vkCmdDrawIndirectCount"));
			device_functions.CmdDrawIndexedIndirectCount = PFN_vkCmdDrawIndexedIndirectCount(functions.GetDeviceProcAddr(vk_device, "vkCmdDrawIndexedIndirectCount"));
		}
		if (enabled_device_extension_names.has(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME)) {
			if (!device_functions.CmdDrawIndirectCount) {
				device_functions.CmdDrawIndirectCount = PFN_vkCmdDrawIndirectCount(functions.GetDeviceProcAddr(vk_device, "vkCmdDrawIndirectCountKHR"));
			}
			if (!device_functions.CmdDrawIndexedIndirectCount) {
				device_functions.CmdDrawIndexedIndirectCount = PFN_vkCmdDrawIndexedIndirectCount(functions.GetDeviceProcAddr(vk_device, "vkCmdDrawIndexedIndirectCountKHR"));
			}
		}

		// Debug marker extensions.
		if (enabled_device_extension_names.has(VK_EXT_DEBUG_MARKER_EXTENSION_NAME)) {
			device_functions.CmdDebugMarkerBeginEXT = (PFN_vkCmdDebugMarkerBeginEXT)functions.GetDeviceProcAddr(vk_device, "vkCmdDebugMarkerBeginEXT");
			device_functions.CmdDebugMarkerEndEXT = (PFN_vkCmdDebugMarkerEndEXT)functions.GetDeviceProcAddr(vk_device, "vkCmdDebugMarkerEndEXT");
			device_functions.CmdDebugMarkerInsertEXT = (PFN_vkCmdDebugMarkerInsertEXT)functions.GetDeviceProcAddr(vk_device, "vkCmdDebugMarkerInsertEXT");
			device_functions.DebugMarkerSetObjectNameEXT = (PFN_vkDebugMarkerSetObjectNameEXT)functions.GetDeviceProcAddr(vk_device, "vkDebugMarkerSetObjectNameEXT");
		}

		// Debug device fault extension.
		if (device_fault_support) {
			device_functions.GetDeviceFaultInfoEXT = (PFN_vkGetDeviceFaultInfoEXT)functions.GetDeviceProcAddr(vk_device, "vkGetDeviceFaultInfoEXT");
		}

		// Device raytracing extensions.
		if (enabled_device_extension_names.has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
			device_functions.CreateAccelerationStructureKHR = PFN_vkCreateAccelerationStructureKHR(functions.GetDeviceProcAddr(vk_device, "vkCreateAccelerationStructureKHR"));
			device_functions.GetAccelerationStructureDeviceAddressKHR = PFN_vkGetAccelerationStructureDeviceAddressKHR(functions.GetDeviceProcAddr(vk_device, "vkGetAccelerationStructureDeviceAddressKHR"));
			device_functions.DestroyAccelerationStructureKHR = PFN_vkDestroyAccelerationStructureKHR(functions.GetDeviceProcAddr(vk_device, "vkDestroyAccelerationStructureKHR"));
			device_functions.GetAccelerationStructureBuildSizesKHR = PFN_vkGetAccelerationStructureBuildSizesKHR(functions.GetDeviceProcAddr(vk_device, "vkGetAccelerationStructureBuildSizesKHR"));
			device_functions.CmdBuildAccelerationStructuresKHR = PFN_vkCmdBuildAccelerationStructuresKHR(functions.GetDeviceProcAddr(vk_device, "vkCmdBuildAccelerationStructuresKHR"));
		}

		if (enabled_device_extension_names.has(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
			device_functions.CreateRaytracingPipelinesKHR = PFN_vkCreateRayTracingPipelinesKHR(functions.GetDeviceProcAddr(vk_device, "vkCreateRayTracingPipelinesKHR"));
			device_functions.GetRayTracingShaderGroupHandlesKHR = PFN_vkGetRayTracingShaderGroupHandlesKHR(functions.GetDeviceProcAddr(vk_device, "vkGetRayTracingShaderGroupHandlesKHR"));
			device_functions.CmdTraceRaysKHR = PFN_vkCmdTraceRaysKHR(functions.GetDeviceProcAddr(vk_device, "vkCmdTraceRaysKHR"));
		}
	}

	if (buffer_device_address_support) {
		device_functions.GetBufferDeviceAddress = _get_buffer_device_address_fn(
				vk_device,
				physical_device_properties.apiVersion,
				enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME),
				functions);
		if (device_functions.GetBufferDeviceAddress == nullptr) {
			buffer_device_address_support = false;
		}
	}

	return OK;
}

Error RenderingDeviceDriverVulkan::_initialize_allocator() {
	VmaAllocatorCreateInfo allocator_info = {};
	allocator_info.physicalDevice = physical_device;
	allocator_info.device = vk_device;
	allocator_info.instance = context_driver->instance_get();
	// Match the negotiated Vulkan API version: RenderingContextDriverVulkan creates VkInstance
	// with app_info.apiVersion == 1.0 on Vulkan 1.0 loaders and 1.2 otherwise. Clamp to the
	// physical device version and VMA's compile-time VMA_VULKAN_VERSION ceiling (drivers/vulkan/SCsub).
	uint32_t max_vma_api_version = VK_API_VERSION_1_2;
#if !defined(USE_VOLK)
#if defined(ANDROID_ENABLED)
	max_vma_api_version = VK_API_VERSION_1_0;
#elif defined(MACOS_ENABLED) || defined(IOS_ENABLED)
	max_vma_api_version = VK_API_VERSION_1_1;
#endif
#endif
	uint32_t instance_max_version = VK_API_VERSION_1_0;
	if (PFN_vkEnumerateInstanceVersion enumerate_instance_version = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")) {
		uint32_t inst_ver = VK_API_VERSION_1_0;
		if (enumerate_instance_version(&inst_ver) == VK_SUCCESS && inst_ver > VK_API_VERSION_1_0) {
			instance_max_version = VK_API_VERSION_1_2;
		}
	}
	const uint32_t device_major = VK_API_VERSION_MAJOR(physical_device_properties.apiVersion);
	const uint32_t device_minor = VK_API_VERSION_MINOR(physical_device_properties.apiVersion);
	uint32_t device_api_version = VK_API_VERSION_1_0;
	if (device_major > 1 || device_minor >= 2) {
		device_api_version = VK_API_VERSION_1_2;
	} else if (device_minor == 1) {
		device_api_version = VK_API_VERSION_1_1;
	}
	allocator_info.vulkanApiVersion = MIN(MIN(device_api_version, instance_max_version), max_vma_api_version);
	if (enabled_device_extension_names.has(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
		allocator_info.flags |= VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE5_BIT;
	}
	if (buffer_device_address_support) {
		allocator_info.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	}
	// See GH-125146 for context.
	if (physical_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_AMD && physical_device_properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
		allocator_info.flags |= VMA_ALLOCATOR_CREATE_IGNORE_MAX_MEMORY_ALLOCATION_COUNT_BIT;
	}
	if (enabled_device_extension_names.has(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
		allocator_info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	}
	if (maintenance_4_support) {
		allocator_info.flags |= VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE4_BIT;
	}
#ifdef ANDROID_ENABLED
	// Mobile UMA platforms share system RAM between CPU and GPU; VMA's desktop
	// 256 MiB default large-heap block size causes severe gl_mtrack over-allocation
	// across Adreno, Mali, and PowerVR drivers. 8 MiB cuts Mali gl_mtrack by
	// 180-280 MiB without hitching (proven across v55/v56/v57 A/B tests).
	allocator_info.preferredLargeHeapBlockSize = 8 * 1024 * 1024;
#endif
	VkResult err = vmaCreateAllocator(&allocator_info, &allocator);
	ERR_FAIL_COND_V_MSG(err, ERR_CANT_CREATE, vformat("Couldn't create Vulkan memory allocator (VkResult error %d).", err));

	// Check for device local, host visible and host coherent memory support.
	const VkPhysicalDeviceMemoryProperties *memory_properties = nullptr;
	vmaGetMemoryProperties(allocator, &memory_properties);

	const VkMemoryPropertyFlags device_local_host_visible_host_coherent_flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

	for (uint32_t i = 0; i < memory_properties->memoryTypeCount; i++) {
		const VkMemoryType &memory_type = memory_properties->memoryTypes[i];

		if ((memory_type.propertyFlags & device_local_host_visible_host_coherent_flags) == device_local_host_visible_host_coherent_flags) {
			// Above 256 MiB is a good indicator for ReBAR or cache-coherent UMA support.
			if (memory_properties->memoryHeaps[memory_type.heapIndex].size > (256 * 1024 * 1024)) {
				device_local_host_visible_host_coherent_memory_support = true;
				break;
			}
		}
	}

	return OK;
}

Error RenderingDeviceDriverVulkan::_initialize_pipeline_cache() {
	pipelines_cache.buffer.resize(sizeof(PipelineCacheHeader));
	PipelineCacheHeader *header = (PipelineCacheHeader *)(pipelines_cache.buffer.ptrw());
	*header = {};
	header->magic = 868 + VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
	header->device_id = physical_device_properties.deviceID;
	header->vendor_id = physical_device_properties.vendorID;
	header->driver_version = physical_device_properties.driverVersion;
	memcpy(header->uuid, physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE);
	header->driver_abi = sizeof(void *);

	pipeline_cache_id = vformat("%x-%x-%x-%s-abi%d",
			int64_t(physical_device_properties.vendorID),
			int64_t(physical_device_properties.deviceID),
			int64_t(physical_device_properties.driverVersion),
			String::hex_encode_buffer(physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE),
			int64_t(sizeof(void *) * 8));

	// Vendor-class compiler thread-safety & memory-envelope guard: ARM Mali/Immortalis
	// (0x13B5, cmpbe_v2), Imagination PowerVR (0x1010), and Qualcomm Adreno (0x5143,
	// libllvm-qgl) can SIGSEGV or pin 1.2-1.8 GB of per-thread LLVM arenas when multiple
	// threads invoke vkCreate*Pipelines concurrently against a shared VkPipelineCache.
	constexpr uint32_t VENDOR_ID_ARM = 0x13B5;
	constexpr uint32_t VENDOR_ID_POWERVR = 0x1010;
	constexpr uint32_t VENDOR_ID_QUALCOMM = 0x5143;
#ifdef ANDROID_ENABLED
	(void)VENDOR_ID_ARM;
	(void)VENDOR_ID_POWERVR;
	(void)VENDOR_ID_QUALCOMM;
	serialize_pipeline_compiles = true;
#else
	serialize_pipeline_compiles = (physical_device_properties.vendorID == VENDOR_ID_ARM ||
			physical_device_properties.vendorID == VENDOR_ID_POWERVR ||
			physical_device_properties.vendorID == VENDOR_ID_QUALCOMM);
#endif

	return OK;
}

namespace {

struct BdaCopyDesc {
	uint64_t src_addr = 0; // 0 => zero-fill dst_addr; non-zero => copy from src_addr.
	uint64_t dst_addr = 0;
	uint32_t size_bytes = 0; // <= 256 bytes, 4-byte aligned.
	uint32_t pad0 = 0;
};
static_assert(sizeof(BdaCopyDesc) == 24, "BdaCopyDesc must match std430 SPIR-V layout");
static_assert(offsetof(BdaCopyDesc, src_addr) == 0, "BdaCopyDesc::src_addr offset must match uvec2 std430 layout");
static_assert(offsetof(BdaCopyDesc, dst_addr) == 8, "BdaCopyDesc::dst_addr offset must match uvec2 std430 layout");
static_assert(offsetof(BdaCopyDesc, size_bytes) == 16, "BdaCopyDesc::size_bytes offset must match std430 layout");
static_assert(offsetof(BdaCopyDesc, pad0) == 20, "BdaCopyDesc::pad0 offset must match std430 layout");

struct BdaClearDesc {
	uint64_t dst_addr = 0;
	uint32_t size_bytes = 0; // 4-byte aligned.
	uint32_t pad0 = 0;
};
static_assert(sizeof(BdaClearDesc) == 16, "BdaClearDesc must match std430 SPIR-V layout");
static_assert(offsetof(BdaClearDesc, dst_addr) == 0, "BdaClearDesc::dst_addr offset must match uvec2 std430 layout");
static_assert(offsetof(BdaClearDesc, size_bytes) == 8, "BdaClearDesc::size_bytes offset must match std430 layout");
static_assert(offsetof(BdaClearDesc, pad0) == 12, "BdaClearDesc::pad0 offset must match std430 layout");

struct BdaTransferPushConstants {
	uint64_t desc_addr = 0;
	uint32_t desc_count = 0;
	uint32_t pad0 = 0;
};
static_assert(sizeof(BdaTransferPushConstants) == 16, "BdaTransferPushConstants must match push constant block");
static_assert(offsetof(BdaTransferPushConstants, desc_addr) == 0, "BdaTransferPushConstants::desc_addr offset must match uvec2 layout");
static_assert(offsetof(BdaTransferPushConstants, desc_count) == 8, "BdaTransferPushConstants::desc_count offset must match layout");
static_assert(offsetof(BdaTransferPushConstants, pad0) == 12, "BdaTransferPushConstants::pad0 offset must match layout");

// Compiled with: glslangValidator -V --target-env vulkan1.1 | spirv-opt --strip-debug -O | spirv-val --target-env vulkan1.1 (and vulkan1.2)
// Verified via spirv-dis: ONLY OpCapability Shader + PhysicalStorageBufferAddresses (ZERO Int64 / ZERO OpTypeInt 64).
// GLSL source (bda_scatter_copy.comp):
//   Coalesced 16-lane sub-warp uvec4 copy/small-clear (4 chunks per 64-thread workgroup, 256 B max per chunk).
//   #version 450
//   #extension GL_EXT_buffer_reference : require
//   #extension GL_EXT_buffer_reference_uvec2 : require
//   layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
//   struct BdaCopyDesc { uvec2 src_addr; uvec2 dst_addr; uint size_bytes; uint pad0; };
//   layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer DescBuf { BdaCopyDesc descs[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer SrcUvec4 { uvec4 data[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 16) writeonly buffer DstUvec4 { uvec4 data[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SrcU32 { uint data[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer DstU32 { uint data[]; };
//   layout(push_constant) uniform PushConstants { uvec2 desc_addr; uint desc_count; uint pad0; } pc;
//   void main() {
//     uint chunk_idx = gl_GlobalInvocationID.x >> 4u; if (chunk_idx >= pc.desc_count) return;
//     uint lane = gl_LocalInvocationID.x & 15u;
//     BdaCopyDesc d = DescBuf(pc.desc_addr).descs[chunk_idx]; uint size_bytes = d.size_bytes;
//     if ((d.src_addr.x | d.src_addr.y) == 0u) {
//       if ((d.dst_addr.x & 15u) == 0u) {
//         uint vec4_count = size_bytes >> 4u;
//         if (lane < vec4_count) { DstUvec4(d.dst_addr).data[lane] = uvec4(0u); }
//         uint tail_words = (size_bytes & 15u) >> 2u;
//         if (lane < tail_words) { DstU32(d.dst_addr).data[(vec4_count << 2u) + lane] = 0u; }
//       } else {
//         uint words = size_bytes >> 2u; DstU32 dst = DstU32(d.dst_addr);
//         for (uint i = lane; i < words; i += 16u) { dst.data[i] = 0u; }
//       }
//     } else {
//       if (((d.src_addr.x | d.dst_addr.x) & 15u) == 0u) {
//         uint vec4_count = size_bytes >> 4u;
//         if (lane < vec4_count) { DstUvec4(d.dst_addr).data[lane] = SrcUvec4(d.src_addr).data[lane]; }
//         uint tail_words = (size_bytes & 15u) >> 2u;
//         if (lane < tail_words) { uint idx = (vec4_count << 2u) + lane; DstU32(d.dst_addr).data[idx] = SrcU32(d.src_addr).data[idx]; }
//       } else {
//         uint words = size_bytes >> 2u; SrcU32 src = SrcU32(d.src_addr); DstU32 dst = DstU32(d.dst_addr);
//         for (uint i = lane; i < words; i += 16u) { dst.data[i] = src.data[i]; }
//       }
//     }
//   }
static const uint32_t kBdaScatterCopySpv[986] = {
	0x07230203u,
	0x00010300u,
	0x0008000bu,
	0x0000010cu,
	0x00000000u,
	0x00020011u,
	0x00000001u,
	0x00020011u,
	0x000014e3u,
	0x0009000au,
	0x5f565053u,
	0x5f52484bu,
	0x73796870u,
	0x6c616369u,
	0x6f74735fu,
	0x65676172u,
	0x6675625fu,
	0x00726566u,
	0x0006000bu,
	0x00000001u,
	0x4c534c47u,
	0x6474732eu,
	0x3035342eu,
	0x00000000u,
	0x0003000eu,
	0x000014e4u,
	0x00000001u,
	0x0007000fu,
	0x00000005u,
	0x00000004u,
	0x6e69616du,
	0x00000000u,
	0x0000000bu,
	0x00000022u,
	0x00060010u,
	0x00000004u,
	0x00000011u,
	0x00000040u,
	0x00000001u,
	0x00000001u,
	0x00040047u,
	0x0000000bu,
	0x0000000bu,
	0x0000001cu,
	0x00030047u,
	0x00000014u,
	0x00000002u,
	0x00050048u,
	0x00000014u,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00050048u,
	0x00000014u,
	0x00000001u,
	0x00000023u,
	0x00000008u,
	0x00050048u,
	0x00000014u,
	0x00000002u,
	0x00000023u,
	0x0000000cu,
	0x00040047u,
	0x00000022u,
	0x0000000bu,
	0x0000001bu,
	0x00050048u,
	0x0000002fu,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00050048u,
	0x0000002fu,
	0x00000001u,
	0x00000023u,
	0x00000008u,
	0x00050048u,
	0x0000002fu,
	0x00000002u,
	0x00000023u,
	0x00000010u,
	0x00050048u,
	0x0000002fu,
	0x00000003u,
	0x00000023u,
	0x00000014u,
	0x00040047u,
	0x00000030u,
	0x00000006u,
	0x00000018u,
	0x00030047u,
	0x00000031u,
	0x00000002u,
	0x00040048u,
	0x00000031u,
	0x00000000u,
	0x00000018u,
	0x00050048u,
	0x00000031u,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00040047u,
	0x00000060u,
	0x00000006u,
	0x00000010u,
	0x00030047u,
	0x00000061u,
	0x00000002u,
	0x00040048u,
	0x00000061u,
	0x00000000u,
	0x00000019u,
	0x00050048u,
	0x00000061u,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00040047u,
	0x00000074u,
	0x00000006u,
	0x00000004u,
	0x00030047u,
	0x00000075u,
	0x00000002u,
	0x00040048u,
	0x00000075u,
	0x00000000u,
	0x00000019u,
	0x00050048u,
	0x00000075u,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00040047u,
	0x000000afu,
	0x00000006u,
	0x00000010u,
	0x00030047u,
	0x000000b0u,
	0x00000002u,
	0x00040048u,
	0x000000b0u,
	0x00000000u,
	0x00000018u,
	0x00050048u,
	0x000000b0u,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00040047u,
	0x000000cbu,
	0x00000006u,
	0x00000004u,
	0x00030047u,
	0x000000ccu,
	0x00000002u,
	0x00040048u,
	0x000000ccu,
	0x00000000u,
	0x00000018u,
	0x00050048u,
	0x000000ccu,
	0x00000000u,
	0x00000023u,
	0x00000000u,
	0x00040047u,
	0x000000f3u,
	0x0000000bu,
	0x00000019u,
	0x00020013u,
	0x00000002u,
	0x00030021u,
	0x00000003u,
	0x00000002u,
	0x00040015u,
	0x00000006u,
	0x00000020u,
	0x00000000u,
	0x00040020u,
	0x00000007u,
	0x00000007u,
	0x00000006u,
	0x00040017u,
	0x00000009u,
	0x00000006u,
	0x00000003u,
	0x00040020u,
	0x0000000au,
	0x00000001u,
	0x00000009u,
	0x0004003bu,
	0x0000000au,
	0x0000000bu,
	0x00000001u,
	0x0004002bu,
	0x00000006u,
	0x0000000cu,
	0x00000000u,
	0x00040020u,
	0x0000000du,
	0x00000001u,
	0x00000006u,
	0x0004002bu,
	0x00000006u,
	0x00000010u,
	0x00000004u,
	0x00040017u,
	0x00000013u,
	0x00000006u,
	0x00000002u,
	0x0005001eu,
	0x00000014u,
	0x00000013u,
	0x00000006u,
	0x00000006u,
	0x00040020u,
	0x00000015u,
	0x00000009u,
	0x00000014u,
	0x0004003bu,
	0x00000015u,
	0x00000016u,
	0x00000009u,
	0x00040015u,
	0x00000017u,
	0x00000020u,
	0x00000001u,
	0x0004002bu,
	0x00000017u,
	0x00000018u,
	0x00000001u,
	0x00040020u,
	0x00000019u,
	0x00000009u,
	0x00000006u,
	0x00020014u,
	0x0000001cu,
	0x0004003bu,
	0x0000000au,
	0x00000022u,
	0x00000001u,
	0x0004002bu,
	0x00000006u,
	0x00000025u,
	0x0000000fu,
	0x0004002bu,
	0x00000017u,
	0x0000002au,
	0x00000000u,
	0x00040020u,
	0x0000002bu,
	0x00000009u,
	0x00000013u,
	0x00030027u,
	0x0000002eu,
	0x000014e5u,
	0x0006001eu,
	0x0000002fu,
	0x00000013u,
	0x00000013u,
	0x00000006u,
	0x00000006u,
	0x0003001du,
	0x00000030u,
	0x0000002fu,
	0x0003001eu,
	0x00000031u,
	0x00000030u,
	0x00040020u,
	0x0000002eu,
	0x000014e5u,
	0x00000031u,
	0x00040020u,
	0x00000034u,
	0x000014e5u,
	0x0000002fu,
	0x00040020u,
	0x00000038u,
	0x00000007u,
	0x00000013u,
	0x0004002bu,
	0x00000006u,
	0x00000047u,
	0x00000001u,
	0x00030027u,
	0x0000005eu,
	0x000014e5u,
	0x00040017u,
	0x0000005fu,
	0x00000006u,
	0x00000004u,
	0x0003001du,
	0x00000060u,
	0x0000005fu,
	0x0003001eu,
	0x00000061u,
	0x00000060u,
	0x00040020u,
	0x0000005eu,
	0x000014e5u,
	0x00000061u,
	0x0007002cu,
	0x0000005fu,
	0x00000064u,
	0x0000000cu,
	0x0000000cu,
	0x0000000cu,
	0x0000000cu,
	0x00040020u,
	0x00000065u,
	0x000014e5u,
	0x0000005fu,
	0x0004002bu,
	0x00000006u,
	0x0000006au,
	0x00000002u,
	0x00030027u,
	0x00000073u,
	0x000014e5u,
	0x0003001du,
	0x00000074u,
	0x00000006u,
	0x0003001eu,
	0x00000075u,
	0x00000074u,
	0x00040020u,
	0x00000073u,
	0x000014e5u,
	0x00000075u,
	0x00040020u,
	0x0000007bu,
	0x000014e5u,
	0x00000006u,
	0x0004002bu,
	0x00000006u,
	0x00000093u,
	0x00000010u,
	0x00030027u,
	0x000000aeu,
	0x000014e5u,
	0x0003001du,
	0x000000afu,
	0x0000005fu,
	0x0003001eu,
	0x000000b0u,
	0x000000afu,
	0x00040020u,
	0x000000aeu,
	0x000014e5u,
	0x000000b0u,
	0x00030027u,
	0x000000cau,
	0x000014e5u,
	0x0003001du,
	0x000000cbu,
	0x00000006u,
	0x0003001eu,
	0x000000ccu,
	0x000000cbu,
	0x00040020u,
	0x000000cau,
	0x000014e5u,
	0x000000ccu,
	0x0004002bu,
	0x00000006u,
	0x000000f2u,
	0x00000040u,
	0x0006002cu,
	0x00000009u,
	0x000000f3u,
	0x000000f2u,
	0x00000047u,
	0x00000047u,
	0x00040020u,
	0x00000105u,
	0x000014e5u,
	0x00000013u,
	0x00050036u,
	0x00000002u,
	0x00000004u,
	0x00000000u,
	0x00000003u,
	0x000200f8u,
	0x00000005u,
	0x0004003bu,
	0x00000038u,
	0x000000fbu,
	0x00000007u,
	0x0004003bu,
	0x00000038u,
	0x000000fau,
	0x00000007u,
	0x000300f7u,
	0x000000f4u,
	0x00000000u,
	0x000300fbu,
	0x0000000cu,
	0x000000f5u,
	0x000200f8u,
	0x000000f5u,
	0x00050041u,
	0x0000000du,
	0x0000000eu,
	0x0000000bu,
	0x0000000cu,
	0x0004003du,
	0x00000006u,
	0x0000000fu,
	0x0000000eu,
	0x000500c2u,
	0x00000006u,
	0x00000011u,
	0x0000000fu,
	0x00000010u,
	0x00050041u,
	0x00000019u,
	0x0000001au,
	0x00000016u,
	0x00000018u,
	0x0004003du,
	0x00000006u,
	0x0000001bu,
	0x0000001au,
	0x000500aeu,
	0x0000001cu,
	0x0000001du,
	0x00000011u,
	0x0000001bu,
	0x000300f7u,
	0x0000001fu,
	0x00000000u,
	0x000400fau,
	0x0000001du,
	0x0000001eu,
	0x0000001fu,
	0x000200f8u,
	0x0000001eu,
	0x000200f9u,
	0x000000f4u,
	0x000200f8u,
	0x0000001fu,
	0x00050041u,
	0x0000000du,
	0x00000023u,
	0x00000022u,
	0x0000000cu,
	0x0004003du,
	0x00000006u,
	0x00000024u,
	0x00000023u,
	0x000500c7u,
	0x00000006u,
	0x00000026u,
	0x00000024u,
	0x00000025u,
	0x00050041u,
	0x0000002bu,
	0x0000002cu,
	0x00000016u,
	0x0000002au,
	0x0004003du,
	0x00000013u,
	0x0000002du,
	0x0000002cu,
	0x0004007cu,
	0x0000002eu,
	0x00000032u,
	0x0000002du,
	0x00060041u,
	0x00000034u,
	0x00000035u,
	0x00000032u,
	0x0000002au,
	0x00000011u,
	0x00050041u,
	0x00000105u,
	0x00000106u,
	0x00000035u,
	0x0000000cu,
	0x0006003du,
	0x00000013u,
	0x00000107u,
	0x00000106u,
	0x00000002u,
	0x00000008u,
	0x00050041u,
	0x00000105u,
	0x00000108u,
	0x00000035u,
	0x00000047u,
	0x0006003du,
	0x00000013u,
	0x00000109u,
	0x00000108u,
	0x00000002u,
	0x00000008u,
	0x00050041u,
	0x0000007bu,
	0x0000010au,
	0x00000035u,
	0x0000006au,
	0x0006003du,
	0x00000006u,
	0x0000010bu,
	0x0000010au,
	0x00000002u,
	0x00000008u,
	0x0003003eu,
	0x000000fau,
	0x00000107u,
	0x0003003eu,
	0x000000fbu,
	0x00000109u,
	0x00050041u,
	0x00000007u,
	0x000000feu,
	0x000000fau,
	0x0000000cu,
	0x0004003du,
	0x00000006u,
	0x00000046u,
	0x000000feu,
	0x00050041u,
	0x00000007u,
	0x000000ffu,
	0x000000fau,
	0x00000047u,
	0x0004003du,
	0x00000006u,
	0x00000049u,
	0x000000ffu,
	0x000500c5u,
	0x00000006u,
	0x0000004au,
	0x00000046u,
	0x00000049u,
	0x000500aau,
	0x0000001cu,
	0x0000004bu,
	0x0000004au,
	0x0000000cu,
	0x000300f7u,
	0x0000004du,
	0x00000000u,
	0x000400fau,
	0x0000004bu,
	0x0000004cu,
	0x00000096u,
	0x000200f8u,
	0x0000004cu,
	0x00050041u,
	0x00000007u,
	0x00000100u,
	0x000000fbu,
	0x0000000cu,
	0x0004003du,
	0x00000006u,
	0x0000004fu,
	0x00000100u,
	0x000500c7u,
	0x00000006u,
	0x00000050u,
	0x0000004fu,
	0x00000025u,
	0x000500aau,
	0x0000001cu,
	0x00000051u,
	0x00000050u,
	0x0000000cu,
	0x000300f7u,
	0x00000053u,
	0x00000000u,
	0x000400fau,
	0x00000051u,
	0x00000052u,
	0x0000007du,
	0x000200f8u,
	0x00000052u,
	0x000500c2u,
	0x00000006u,
	0x00000056u,
	0x0000010bu,
	0x00000010u,
	0x000500b0u,
	0x0000001cu,
	0x00000059u,
	0x00000026u,
	0x00000056u,
	0x000300f7u,
	0x0000005bu,
	0x00000000u,
	0x000400fau,
	0x00000059u,
	0x0000005au,
	0x0000005bu,
	0x000200f8u,
	0x0000005au,
	0x0004007cu,
	0x0000005eu,
	0x00000062u,
	0x00000109u,
	0x00060041u,
	0x00000065u,
	0x00000066u,
	0x00000062u,
	0x0000002au,
	0x00000026u,
	0x0005003eu,
	0x00000066u,
	0x00000064u,
	0x00000002u,
	0x00000010u,
	0x000200f9u,
	0x0000005bu,
	0x000200f8u,
	0x0000005bu,
	0x000500c7u,
	0x00000006u,
	0x00000069u,
	0x0000010bu,
	0x00000025u,
	0x000500c2u,
	0x00000006u,
	0x0000006bu,
	0x00000069u,
	0x0000006au,
	0x000500b0u,
	0x0000001cu,
	0x0000006eu,
	0x00000026u,
	0x0000006bu,
	0x000300f7u,
	0x00000070u,
	0x00000000u,
	0x000400fau,
	0x0000006eu,
	0x0000006fu,
	0x00000070u,
	0x000200f8u,
	0x0000006fu,
	0x0004007cu,
	0x00000073u,
	0x00000076u,
	0x00000109u,
	0x000500c4u,
	0x00000006u,
	0x00000078u,
	0x00000056u,
	0x0000006au,
	0x00050080u,
	0x00000006u,
	0x0000007au,
	0x00000078u,
	0x00000026u,
	0x00060041u,
	0x0000007bu,
	0x0000007cu,
	0x00000076u,
	0x0000002au,
	0x0000007au,
	0x0005003eu,
	0x0000007cu,
	0x0000000cu,
	0x00000002u,
	0x00000004u,
	0x000200f9u,
	0x00000070u,
	0x000200f8u,
	0x00000070u,
	0x000200f9u,
	0x00000053u,
	0x000200f8u,
	0x0000007du,
	0x000500c2u,
	0x00000006u,
	0x00000080u,
	0x0000010bu,
	0x0000006au,
	0x0004007cu,
	0x00000073u,
	0x00000085u,
	0x00000109u,
	0x000200f9u,
	0x00000088u,
	0x000200f8u,
	0x00000088u,
	0x000700f5u,
	0x00000006u,
	0x00000104u,
	0x00000026u,
	0x0000007du,
	0x00000095u,
	0x00000089u,
	0x000500b0u,
	0x0000001cu,
	0x0000008fu,
	0x00000104u,
	0x00000080u,
	0x000400f6u,
	0x0000008au,
	0x00000089u,
	0x00000000u,
	0x000400fau,
	0x0000008fu,
	0x00000089u,
	0x0000008au,
	0x000200f8u,
	0x00000089u,
	0x00060041u,
	0x0000007bu,
	0x00000092u,
	0x00000085u,
	0x0000002au,
	0x00000104u,
	0x0005003eu,
	0x00000092u,
	0x0000000cu,
	0x00000002u,
	0x00000004u,
	0x00050080u,
	0x00000006u,
	0x00000095u,
	0x00000104u,
	0x00000093u,
	0x000200f9u,
	0x00000088u,
	0x000200f8u,
	0x0000008au,
	0x000200f9u,
	0x00000053u,
	0x000200f8u,
	0x00000053u,
	0x000200f9u,
	0x0000004du,
	0x000200f8u,
	0x00000096u,
	0x0004003du,
	0x00000006u,
	0x00000098u,
	0x000000feu,
	0x00050041u,
	0x00000007u,
	0x00000102u,
	0x000000fbu,
	0x0000000cu,
	0x0004003du,
	0x00000006u,
	0x0000009au,
	0x00000102u,
	0x000500c5u,
	0x00000006u,
	0x0000009bu,
	0x00000098u,
	0x0000009au,
	0x000500c7u,
	0x00000006u,
	0x0000009cu,
	0x0000009bu,
	0x00000025u,
	0x000500aau,
	0x0000001cu,
	0x0000009du,
	0x0000009cu,
	0x0000000cu,
	0x000300f7u,
	0x0000009fu,
	0x00000000u,
	0x000400fau,
	0x0000009du,
	0x0000009eu,
	0x000000d2u,
	0x000200f8u,
	0x0000009eu,
	0x000500c2u,
	0x00000006u,
	0x000000a2u,
	0x0000010bu,
	0x00000010u,
	0x000500b0u,
	0x0000001cu,
	0x000000a5u,
	0x00000026u,
	0x000000a2u,
	0x000300f7u,
	0x000000a7u,
	0x00000000u,
	0x000400fau,
	0x000000a5u,
	0x000000a6u,
	0x000000a7u,
	0x000200f8u,
	0x000000a6u,
	0x0004007cu,
	0x0000005eu,
	0x000000aau,
	0x00000109u,
	0x0004007cu,
	0x000000aeu,
	0x000000b1u,
	0x00000107u,
	0x00060041u,
	0x00000065u,
	0x000000b3u,
	0x000000b1u,
	0x0000002au,
	0x00000026u,
	0x0006003du,
	0x0000005fu,
	0x000000b4u,
	0x000000b3u,
	0x00000002u,
	0x00000010u,
	0x00060041u,
	0x00000065u,
	0x000000b5u,
	0x000000aau,
	0x0000002au,
	0x00000026u,
	0x0005003eu,
	0x000000b5u,
	0x000000b4u,
	0x00000002u,
	0x00000010u,
	0x000200f9u,
	0x000000a7u,
	0x000200f8u,
	0x000000a7u,
	0x000500c7u,
	0x00000006u,
	0x000000b8u,
	0x0000010bu,
	0x00000025u,
	0x000500c2u,
	0x00000006u,
	0x000000b9u,
	0x000000b8u,
	0x0000006au,
	0x000500b0u,
	0x0000001cu,
	0x000000bcu,
	0x00000026u,
	0x000000b9u,
	0x000300f7u,
	0x000000beu,
	0x00000000u,
	0x000400fau,
	0x000000bcu,
	0x000000bdu,
	0x000000beu,
	0x000200f8u,
	0x000000bdu,
	0x000500c4u,
	0x00000006u,
	0x000000c1u,
	0x000000a2u,
	0x0000006au,
	0x00050080u,
	0x00000006u,
	0x000000c3u,
	0x000000c1u,
	0x00000026u,
	0x0004007cu,
	0x00000073u,
	0x000000c6u,
	0x00000109u,
	0x0004007cu,
	0x000000cau,
	0x000000cdu,
	0x00000107u,
	0x00060041u,
	0x0000007bu,
	0x000000cfu,
	0x000000cdu,
	0x0000002au,
	0x000000c3u,
	0x0006003du,
	0x00000006u,
	0x000000d0u,
	0x000000cfu,
	0x00000002u,
	0x00000004u,
	0x00060041u,
	0x0000007bu,
	0x000000d1u,
	0x000000c6u,
	0x0000002au,
	0x000000c3u,
	0x0005003eu,
	0x000000d1u,
	0x000000d0u,
	0x00000002u,
	0x00000004u,
	0x000200f9u,
	0x000000beu,
	0x000200f8u,
	0x000000beu,
	0x000200f9u,
	0x0000009fu,
	0x000200f8u,
	0x000000d2u,
	0x000500c2u,
	0x00000006u,
	0x000000d5u,
	0x0000010bu,
	0x0000006au,
	0x0004007cu,
	0x000000cau,
	0x000000dau,
	0x00000107u,
	0x0004007cu,
	0x00000073u,
	0x000000deu,
	0x00000109u,
	0x000200f9u,
	0x000000e1u,
	0x000200f8u,
	0x000000e1u,
	0x000700f5u,
	0x00000006u,
	0x00000103u,
	0x00000026u,
	0x000000d2u,
	0x000000f1u,
	0x000000e2u,
	0x000500b0u,
	0x0000001cu,
	0x000000e8u,
	0x00000103u,
	0x000000d5u,
	0x000400f6u,
	0x000000e3u,
	0x000000e2u,
	0x00000000u,
	0x000400fau,
	0x000000e8u,
	0x000000e2u,
	0x000000e3u,
	0x000200f8u,
	0x000000e2u,
	0x00060041u,
	0x0000007bu,
	0x000000edu,
	0x000000dau,
	0x0000002au,
	0x00000103u,
	0x0006003du,
	0x00000006u,
	0x000000eeu,
	0x000000edu,
	0x00000002u,
	0x00000004u,
	0x00060041u,
	0x0000007bu,
	0x000000efu,
	0x000000deu,
	0x0000002au,
	0x00000103u,
	0x0005003eu,
	0x000000efu,
	0x000000eeu,
	0x00000002u,
	0x00000004u,
	0x00050080u,
	0x00000006u,
	0x000000f1u,
	0x00000103u,
	0x00000093u,
	0x000200f9u,
	0x000000e1u,
	0x000200f8u,
	0x000000e3u,
	0x000200f9u,
	0x0000009fu,
	0x000200f8u,
	0x0000009fu,
	0x000200f9u,
	0x0000004du,
	0x000200f8u,
	0x0000004du,
	0x000200f9u,
	0x000000f4u,
	0x000200f8u,
	0x000000f4u,
	0x000100fdu,
	0x00010038u,
};

// Compiled with: glslangValidator -V --target-env vulkan1.1 | spirv-opt --strip-debug -O | spirv-val --target-env vulkan1.1 (and vulkan1.2)
// Verified via spirv-dis: ONLY OpCapability Shader + PhysicalStorageBufferAddresses (ZERO Int64 / ArrayStride 16 struct / Aligned 8).
// GLSL source (bda_bulk_clear.comp):
//   Loop-free coalesced 64-lane warp uvec4 bulk clear (4 KiB max per chunk, 4 unrolled uvec4 stores/lane,
//   matching kBdaScatterCopySpv's Adreno QGLC-safe GlobalInvocationID + loop-free DstUvec4 idiom; uvec4 desc load; 4B fallback).
//   #version 450
//   #extension GL_EXT_buffer_reference : require
//   #extension GL_EXT_buffer_reference_uvec2 : require
//   layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ClearDescBuf { uvec4 descs[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 16) writeonly buffer DstUvec4 { uvec4 data[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer DstU32 { uint data[]; };
//   layout(push_constant) uniform PushConstants { uvec2 desc_addr; uint desc_count; uint pad0; } pc;
//   void main() {
//     uint chunk_idx = gl_GlobalInvocationID.x >> 6u; if (chunk_idx >= pc.desc_count) return;
//     uint lid = gl_LocalInvocationID.x;
//     uvec4 d = ClearDescBuf(pc.desc_addr).descs[chunk_idx];
//     uvec2 dst_addr = d.xy; uint size_bytes = d.z;
//     if ((dst_addr.x & 15u) == 0u) {
//       uint vec4_count = size_bytes >> 4u;
//       if (lid < vec4_count) { DstUvec4(dst_addr).data[lid] = uvec4(0u); }
//       uint i1 = lid + 64u; if (i1 < vec4_count) { DstUvec4(dst_addr).data[i1] = uvec4(0u); }
//       uint i2 = lid + 128u; if (i2 < vec4_count) { DstUvec4(dst_addr).data[i2] = uvec4(0u); }
//       uint i3 = lid + 192u; if (i3 < vec4_count) { DstUvec4(dst_addr).data[i3] = uvec4(0u); }
//       uint tail_words = (size_bytes & 15u) >> 2u;
//       if (lid < tail_words) { DstU32(dst_addr).data[(vec4_count << 2u) + lid] = 0u; }
//     } else {
//       uint words = size_bytes >> 2u; DstU32 dst = DstU32(dst_addr);
//       for (uint i = lid; i < words; i += 64u) { dst.data[i] = 0u; }
//     }
//   }
// clang-format off
static const uint32_t kBdaBulkClearSpv[720] = {
	0x07230203u, 0x00010300u, 0x0008000bu, 0x000000afu, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
	0x000014e3u, 0x0009000au, 0x5f565053u, 0x5f52484bu, 0x73796870u, 0x6c616369u, 0x6f74735fu, 0x65676172u,
	0x6675625fu, 0x00726566u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u,
	0x0003000eu, 0x000014e4u, 0x00000001u, 0x0007000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u,
	0x0000000bu, 0x00000022u, 0x00060010u, 0x00000004u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u,
	0x00040047u, 0x0000000bu, 0x0000000bu, 0x0000001cu, 0x00030047u, 0x00000014u, 0x00000002u, 0x00050048u,
	0x00000014u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000014u, 0x00000001u, 0x00000023u,
	0x00000008u, 0x00050048u, 0x00000014u, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00040047u, 0x00000022u,
	0x0000000bu, 0x0000001bu, 0x00040047u, 0x0000002du, 0x00000006u, 0x00000010u, 0x00030047u, 0x0000002eu,
	0x00000002u, 0x00040048u, 0x0000002eu, 0x00000000u, 0x00000018u, 0x00050048u, 0x0000002eu, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00040047u, 0x0000004eu, 0x00000006u, 0x00000010u, 0x00030047u, 0x0000004fu,
	0x00000002u, 0x00040048u, 0x0000004fu, 0x00000000u, 0x00000019u, 0x00050048u, 0x0000004fu, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00040047u, 0x00000086u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000087u,
	0x00000002u, 0x00040048u, 0x00000087u, 0x00000000u, 0x00000019u, 0x00050048u, 0x00000087u, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00040047u, 0x000000a7u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u,
	0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u,
	0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u,
	0x0000000au, 0x00000001u, 0x00000009u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu,
	0x00000006u, 0x0000000cu, 0x00000000u, 0x00040020u, 0x0000000du, 0x00000001u, 0x00000006u, 0x0004002bu,
	0x00000006u, 0x00000010u, 0x00000006u, 0x00040017u, 0x00000013u, 0x00000006u, 0x00000002u, 0x0005001eu,
	0x00000014u, 0x00000013u, 0x00000006u, 0x00000006u, 0x00040020u, 0x00000015u, 0x00000009u, 0x00000014u,
	0x0004003bu, 0x00000015u, 0x00000016u, 0x00000009u, 0x00040015u, 0x00000017u, 0x00000020u, 0x00000001u,
	0x0004002bu, 0x00000017u, 0x00000018u, 0x00000001u, 0x00040020u, 0x00000019u, 0x00000009u, 0x00000006u,
	0x00020014u, 0x0000001cu, 0x0004003bu, 0x0000000au, 0x00000022u, 0x00000001u, 0x00040017u, 0x00000025u,
	0x00000006u, 0x00000004u, 0x00040020u, 0x00000026u, 0x00000007u, 0x00000025u, 0x0004002bu, 0x00000017u,
	0x00000028u, 0x00000000u, 0x00040020u, 0x00000029u, 0x00000009u, 0x00000013u, 0x00030027u, 0x0000002cu,
	0x000014e5u, 0x0003001du, 0x0000002du, 0x00000025u, 0x0003001eu, 0x0000002eu, 0x0000002du, 0x00040020u,
	0x0000002cu, 0x000014e5u, 0x0000002eu, 0x00040020u, 0x00000031u, 0x000014e5u, 0x00000025u, 0x00040020u,
	0x00000034u, 0x00000007u, 0x00000013u, 0x0004002bu, 0x00000006u, 0x00000039u, 0x00000002u, 0x0004002bu,
	0x00000006u, 0x0000003eu, 0x0000000fu, 0x0004002bu, 0x00000006u, 0x00000045u, 0x00000004u, 0x00030027u,
	0x0000004du, 0x000014e5u, 0x0003001du, 0x0000004eu, 0x00000025u, 0x0003001eu, 0x0000004fu, 0x0000004eu,
	0x00040020u, 0x0000004du, 0x000014e5u, 0x0000004fu, 0x0007002cu, 0x00000025u, 0x00000052u, 0x0000000cu,
	0x0000000cu, 0x0000000cu, 0x0000000cu, 0x0004002bu, 0x00000006u, 0x00000056u, 0x00000040u, 0x0004002bu,
	0x00000006u, 0x00000063u, 0x00000080u, 0x0004002bu, 0x00000006u, 0x00000070u, 0x000000c0u, 0x00030027u,
	0x00000085u, 0x000014e5u, 0x0003001du, 0x00000086u, 0x00000006u, 0x0003001eu, 0x00000087u, 0x00000086u,
	0x00040020u, 0x00000085u, 0x000014e5u, 0x00000087u, 0x00040020u, 0x0000008du, 0x000014e5u, 0x00000006u,
	0x0004002bu, 0x00000006u, 0x000000a6u, 0x00000001u, 0x0006002cu, 0x00000009u, 0x000000a7u, 0x00000056u,
	0x000000a6u, 0x000000a6u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u,
	0x00000005u, 0x0004003bu, 0x00000026u, 0x00000027u, 0x00000007u, 0x0004003bu, 0x00000034u, 0x00000035u,
	0x00000007u, 0x000300f7u, 0x000000a8u, 0x00000000u, 0x000300fbu, 0x0000000cu, 0x000000a9u, 0x000200f8u,
	0x000000a9u, 0x00050041u, 0x0000000du, 0x0000000eu, 0x0000000bu, 0x0000000cu, 0x0004003du, 0x00000006u,
	0x0000000fu, 0x0000000eu, 0x000500c2u, 0x00000006u, 0x00000011u, 0x0000000fu, 0x00000010u, 0x00050041u,
	0x00000019u, 0x0000001au, 0x00000016u, 0x00000018u, 0x0004003du, 0x00000006u, 0x0000001bu, 0x0000001au,
	0x000500aeu, 0x0000001cu, 0x0000001du, 0x00000011u, 0x0000001bu, 0x000300f7u, 0x0000001fu, 0x00000000u,
	0x000400fau, 0x0000001du, 0x0000001eu, 0x0000001fu, 0x000200f8u, 0x0000001eu, 0x000200f9u, 0x000000a8u,
	0x000200f8u, 0x0000001fu, 0x00050041u, 0x0000000du, 0x00000023u, 0x00000022u, 0x0000000cu, 0x0004003du,
	0x00000006u, 0x00000024u, 0x00000023u, 0x00050041u, 0x00000029u, 0x0000002au, 0x00000016u, 0x00000028u,
	0x0004003du, 0x00000013u, 0x0000002bu, 0x0000002au, 0x0004007cu, 0x0000002cu, 0x0000002fu, 0x0000002bu,
	0x00060041u, 0x00000031u, 0x00000032u, 0x0000002fu, 0x00000028u, 0x00000011u, 0x0006003du, 0x00000025u,
	0x00000033u, 0x00000032u, 0x00000002u, 0x00000010u, 0x0003003eu, 0x00000027u, 0x00000033u, 0x0007004fu,
	0x00000013u, 0x00000037u, 0x00000033u, 0x00000033u, 0x00000000u, 0x00000001u, 0x0003003eu, 0x00000035u,
	0x00000037u, 0x00050041u, 0x00000007u, 0x0000003au, 0x00000027u, 0x00000039u, 0x0004003du, 0x00000006u,
	0x0000003bu, 0x0000003au, 0x00050041u, 0x00000007u, 0x0000003cu, 0x00000035u, 0x0000000cu, 0x0004003du,
	0x00000006u, 0x0000003du, 0x0000003cu, 0x000500c7u, 0x00000006u, 0x0000003fu, 0x0000003du, 0x0000003eu,
	0x000500aau, 0x0000001cu, 0x00000040u, 0x0000003fu, 0x0000000cu, 0x000300f7u, 0x00000042u, 0x00000000u,
	0x000400fau, 0x00000040u, 0x00000041u, 0x0000008fu, 0x000200f8u, 0x00000041u, 0x000500c2u, 0x00000006u,
	0x00000046u, 0x0000003bu, 0x00000045u, 0x000500b0u, 0x0000001cu, 0x00000049u, 0x00000024u, 0x00000046u,
	0x000300f7u, 0x0000004bu, 0x00000000u, 0x000400fau, 0x00000049u, 0x0000004au, 0x0000004bu, 0x000200f8u,
	0x0000004au, 0x0004007cu, 0x0000004du, 0x00000050u, 0x00000037u, 0x00060041u, 0x00000031u, 0x00000053u,
	0x00000050u, 0x00000028u, 0x00000024u, 0x0005003eu, 0x00000053u, 0x00000052u, 0x00000002u, 0x00000010u,
	0x000200f9u, 0x0000004bu, 0x000200f8u, 0x0000004bu, 0x00050080u, 0x00000006u, 0x00000057u, 0x00000024u,
	0x00000056u, 0x000500b0u, 0x0000001cu, 0x0000005au, 0x00000057u, 0x00000046u, 0x000300f7u, 0x0000005cu,
	0x00000000u, 0x000400fau, 0x0000005au, 0x0000005bu, 0x0000005cu, 0x000200f8u, 0x0000005bu, 0x0004007cu,
	0x0000004du, 0x0000005eu, 0x00000037u, 0x00060041u, 0x00000031u, 0x00000060u, 0x0000005eu, 0x00000028u,
	0x00000057u, 0x0005003eu, 0x00000060u, 0x00000052u, 0x00000002u, 0x00000010u, 0x000200f9u, 0x0000005cu,
	0x000200f8u, 0x0000005cu, 0x00050080u, 0x00000006u, 0x00000064u, 0x00000024u, 0x00000063u, 0x000500b0u,
	0x0000001cu, 0x00000067u, 0x00000064u, 0x00000046u, 0x000300f7u, 0x00000069u, 0x00000000u, 0x000400fau,
	0x00000067u, 0x00000068u, 0x00000069u, 0x000200f8u, 0x00000068u, 0x0004007cu, 0x0000004du, 0x0000006bu,
	0x00000037u, 0x00060041u, 0x00000031u, 0x0000006du, 0x0000006bu, 0x00000028u, 0x00000064u, 0x0005003eu,
	0x0000006du, 0x00000052u, 0x00000002u, 0x00000010u, 0x000200f9u, 0x00000069u, 0x000200f8u, 0x00000069u,
	0x00050080u, 0x00000006u, 0x00000071u, 0x00000024u, 0x00000070u, 0x000500b0u, 0x0000001cu, 0x00000074u,
	0x00000071u, 0x00000046u, 0x000300f7u, 0x00000076u, 0x00000000u, 0x000400fau, 0x00000074u, 0x00000075u,
	0x00000076u, 0x000200f8u, 0x00000075u, 0x0004007cu, 0x0000004du, 0x00000078u, 0x00000037u, 0x00060041u,
	0x00000031u, 0x0000007au, 0x00000078u, 0x00000028u, 0x00000071u, 0x0005003eu, 0x0000007au, 0x00000052u,
	0x00000002u, 0x00000010u, 0x000200f9u, 0x00000076u, 0x000200f8u, 0x00000076u, 0x000500c7u, 0x00000006u,
	0x0000007du, 0x0000003bu, 0x0000003eu, 0x000500c2u, 0x00000006u, 0x0000007eu, 0x0000007du, 0x00000039u,
	0x000500b0u, 0x0000001cu, 0x00000081u, 0x00000024u, 0x0000007eu, 0x000300f7u, 0x00000083u, 0x00000000u,
	0x000400fau, 0x00000081u, 0x00000082u, 0x00000083u, 0x000200f8u, 0x00000082u, 0x0004007cu, 0x00000085u,
	0x00000088u, 0x00000037u, 0x000500c4u, 0x00000006u, 0x0000008au, 0x00000046u, 0x00000039u, 0x00050080u,
	0x00000006u, 0x0000008cu, 0x0000008au, 0x00000024u, 0x00060041u, 0x0000008du, 0x0000008eu, 0x00000088u,
	0x00000028u, 0x0000008cu, 0x0005003eu, 0x0000008eu, 0x0000000cu, 0x00000002u, 0x00000004u, 0x000200f9u,
	0x00000083u, 0x000200f8u, 0x00000083u, 0x000200f9u, 0x00000042u, 0x000200f8u, 0x0000008fu, 0x000500c2u,
	0x00000006u, 0x00000092u, 0x0000003bu, 0x00000039u, 0x0004007cu, 0x00000085u, 0x00000096u, 0x00000037u,
	0x000200f9u, 0x00000099u, 0x000200f8u, 0x00000099u, 0x000700f5u, 0x00000006u, 0x000000aeu, 0x00000024u,
	0x0000008fu, 0x000000a5u, 0x0000009au, 0x000500b0u, 0x0000001cu, 0x000000a0u, 0x000000aeu, 0x00000092u,
	0x000400f6u, 0x0000009bu, 0x0000009au, 0x00000000u, 0x000400fau, 0x000000a0u, 0x0000009au, 0x0000009bu,
	0x000200f8u, 0x0000009au, 0x00060041u, 0x0000008du, 0x000000a3u, 0x00000096u, 0x00000028u, 0x000000aeu,
	0x0005003eu, 0x000000a3u, 0x0000000cu, 0x00000002u, 0x00000004u, 0x00050080u, 0x00000006u, 0x000000a5u,
	0x000000aeu, 0x00000056u, 0x000200f9u, 0x00000099u, 0x000200f8u, 0x0000009bu, 0x000200f9u, 0x00000042u,
	0x000200f8u, 0x00000042u, 0x000200f9u, 0x000000a8u, 0x000200f8u, 0x000000a8u, 0x000100fdu, 0x00010038u,
};
// clang-format on

static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, output_meta_addr) == 0, "GuardFusedDesc::output_meta_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, source_count_addr) == 8, "GuardFusedDesc::source_count_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, source_gate_addrs) == 16, "GuardFusedDesc::source_gate_addrs offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, proof_addr) == 48, "GuardFusedDesc::proof_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, scratch_addr) == 56, "GuardFusedDesc::scratch_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, status_addr) == 64, "GuardFusedDesc::status_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, commands_addr) == 72, "GuardFusedDesc::commands_addr offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, output_meta_words) == 80, "GuardFusedDesc::output_meta_words offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, proof_surfaces_len) == 104, "GuardFusedDesc::proof_surfaces_len offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, scratch_words) == 108, "GuardFusedDesc::scratch_words offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, status_words) == 112, "GuardFusedDesc::status_words offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, commands_words) == 116, "GuardFusedDesc::commands_words offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, capacity) == 120, "GuardFusedDesc::capacity offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, flags) == 136, "GuardFusedDesc::flags offset mismatch");
static_assert(offsetof(RDD::ParticlesExternalGuardFusedDesc, reserved) == 140, "GuardFusedDesc::reserved offset mismatch");

// Compiled with: glslangValidator -V --target-env vulkan1.1 | spirv-opt --strip-debug -O | spirv-val --target-env vulkan1.1 (and vulkan1.2)
// Verified via spirv-dis: ONLY OpCapability Shader + PhysicalStorageBufferAddresses (ZERO Int64 / ZERO OpTypeInt 64).
// GLSL source (bda_particles_external_guard_fused.comp):
//   Batched fused MODE_INIT_FINALIZE ParticlesExternalGuard covering INSTANCE_192, INSTANCE_64, and INDEXED_144 (64 items/WG).
//   #version 450
//   #extension GL_EXT_buffer_reference : require
//   #extension GL_EXT_buffer_reference_uvec2 : require
//
//   layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
//
//   const uint FLAG_INDEXED144 = 1u << 0;
//   const uint FLAG_INSTANCE64 = 1u << 1;
//   const uint FLAG_MODE_EMPTY = 1u << 2;
//   const uint FLAG_MOTION_DISABLED = 1u << 3;
//   const uint FLAG_AUX_PARAMS_ENABLED = 1u << 4;
//
//   const uint EXTERNAL_MAX_SURFACES = 2048u;
//   const uint SOURCE_FAULT = 1u;
//   const uint COUNT_FAULT = 2u;
//   const uint META_FAULT = 4u;
//   const uint NUMERIC_FAULT = 16u;
//   const uint MAX_MESH_VARIANTS = 8u;
//   const uint MESH_FIRST_OFFSET = 16u;
//   const uint MESH_COUNT_OFFSET = 24u;
//   const uint INDICES_PER_SEGMENT = 6u;
//   const uint SOFT_BOUNDS_CULL_FLAG = 1u;
//
//   struct GuardFusedDesc {
//   	uvec2 output_meta_addr;
//   	uvec2 source_count_addr;
//   	uvec2 source_gate0_addr;
//   	uvec2 source_gate1_addr;
//   	uvec2 source_gate2_addr;
//   	uvec2 source_gate3_addr;
//   	uvec2 proof_addr;
//   	uvec2 scratch_addr;
//   	uvec2 status_addr;
//   	uvec2 commands_addr;
//   	uint output_meta_words;
//   	uint source_count_words;
//   	uint source_gate0_words;
//   	uint source_gate1_words;
//   	uint source_gate2_words;
//   	uint source_gate3_words;
//   	uint proof_surfaces_len;
//   	uint scratch_words;
//   	uint status_words;
//   	uint commands_words;
//   	uint capacity;
//   	uint sequence_low;
//   	uint sequence_high;
//   	uint surface_count;
//   	uint flags;
//   	uint reserved;
//   };
//
//   struct SurfaceProof {
//   	vec4 current_mesh_min;
//   	vec4 current_mesh_max;
//   	vec4 current_displacement_min;
//   	vec4 current_displacement_max;
//   	vec4 previous_mesh_min;
//   	vec4 previous_mesh_max;
//   	vec4 previous_displacement_min;
//   	vec4 previous_displacement_max;
//   	uvec4 command;
//   };
//
//   struct RibbonSurfaceProof {
//   	vec4 current_displacement_min;
//   	vec4 current_displacement_max;
//   	vec4 previous_displacement_min;
//   	vec4 previous_displacement_max;
//   	uvec4 command;
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer DescBuf {
//   	GuardFusedDesc descs[];
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer U32Read {
//   	uint words[];
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 4) buffer U32RW {
//   	uint words[];
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ProofHeaderBuf {
//   	vec4 current_decl_min;
//   	vec4 current_decl_max;
//   	vec4 previous_decl_min;
//   	vec4 previous_decl_max;
//   	vec4 cull_min;
//   	vec4 cull_max;
//   	vec4 current_host_inverse_rows[3];
//   	vec4 previous_host_inverse_rows[3];
//   	uvec4 source_accessor;
//   	uvec4 source_gate_words;
//   	uvec4 options;
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ProofInstanceBuf {
//   	vec4 header_pad[15];
//   	SurfaceProof surfaces[];
//   };
//
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ProofIndexed144Buf {
//   	vec4 header_pad[15];
//   	RibbonSurfaceProof surfaces[];
//   };
//
//   layout(push_constant) uniform PushConstants {
//   	uvec2 desc_addr;
//   	uint desc_count;
//   	uint pad0;
//   }
//   pc;
//
//   uint finite_vec3_bad(vec3 v) {
//   	uvec3 m = floatBitsToUint(v) & uvec3(0x7fffffffu);
//   	return uint(!all(lessThan(m, uvec3(0x7f800000u)))) | uint(!all(greaterThanEqual(m - uvec3(1u), uvec3(0x007fffffu))));
//   }
//
//   uint finite_vec4_bad(vec4 v) {
//   	uvec4 m = floatBitsToUint(v) & uvec4(0x7fffffffu);
//   	return uint(!all(lessThan(m, uvec4(0x7f800000u)))) | uint(!all(greaterThanEqual(m - uvec4(1u), uvec4(0x007fffffu))));
//   }
//
//   uint bounds_shape_bad(vec4 lower, vec4 upper, bool strict) {
//   	uint cmp_bad = strict ? uint(!all(lessThan(lower.xyz, upper.xyz))) : uint(!all(lessThanEqual(lower.xyz, upper.xyz)));
//   	return finite_vec3_bad(lower.xyz) | finite_vec3_bad(upper.xyz) |
//   			uint((floatBitsToUint(lower.w) | floatBitsToUint(upper.w)) != 0u) | cmp_bad;
//   }
//
//   void main() {
//   	uint idx = gl_GlobalInvocationID.x;
//   	if (idx >= pc.desc_count) {
//   		return;
//   	}
//   	GuardFusedDesc d = DescBuf(pc.desc_addr).descs[idx];
//   	if (d.scratch_words < 16u || d.status_words < 8u) {
//   		return;
//   	}
//
//   	bool is_indexed144 = (d.flags & FLAG_INDEXED144) != 0u;
//   	bool is_instance64 = (d.flags & FLAG_INSTANCE64) != 0u;
//   	bool mode_empty = (d.flags & FLAG_MODE_EMPTY) != 0u;
//   	bool motion_disabled = (d.flags & FLAG_MOTION_DISABLED) != 0u;
//   	bool aux_enabled = (d.flags & FLAG_AUX_PARAMS_ENABLED) != 0u;
//
//   	U32RW scratch = U32RW(d.scratch_addr);
//   	U32RW status = U32RW(d.status_addr);
//   	U32RW commands = U32RW(d.commands_addr);
//   	ProofHeaderBuf proof_hdr = ProofHeaderBuf(d.proof_addr);
//
//   	for (uint i = 0u; i < 16u; i++) {
//   		scratch.words[i] = 0u;
//   	}
//   	scratch.words[9] = 0xffffffffu;
//   	scratch.words[11] = d.surface_count;
//
//   	uvec4 source_accessor = proof_hdr.source_accessor;
//   	uvec4 source_gate_words = proof_hdr.source_gate_words;
//   	uvec4 options = proof_hdr.options;
//   	uint mesh_variant_count = is_indexed144 ? 0u : options.z;
//
//   	if (!is_indexed144) {
//   		scratch.words[12] = mesh_variant_count;
//   		if (d.scratch_words >= 32u) {
//   			for (uint m = 0u; m < MAX_MESH_VARIANTS; m++) {
//   				scratch.words[MESH_FIRST_OFFSET + m] = 0xffffffffu;
//   				scratch.words[MESH_COUNT_OFFSET + m] = 0u;
//   			}
//   		}
//   	}
//
//   	bool valid_surface_span = (uint(d.surface_count > 0u) &
//   			uint(d.surface_count <= EXTERNAL_MAX_SURFACES) &
//   			uint(d.surface_count <= d.commands_words / 5u) &
//   			uint(d.surface_count <= d.proof_surfaces_len)) != 0u;
//
//   	uint initial_fault = 0u;
//   	if (mode_empty && d.capacity != 0u) {
//   		initial_fault |= COUNT_FAULT;
//   	}
//   	uint max_capacity = is_indexed144 ? (1u << 18u) : (1u << 20u);
//   	if (!valid_surface_span || d.capacity > max_capacity) {
//   		initial_fault |= META_FAULT;
//   	}
//
//   	uint expected_profile = is_indexed144 ? 2u : (is_instance64 ? 6u : 1u);
//   	uint meta0 = 0u;
//   	if (d.output_meta_words < 8u) {
//   		initial_fault |= META_FAULT;
//   	} else {
//   		U32Read output_meta = U32Read(d.output_meta_addr);
//   		uint m0 = output_meta.words[0];
//   		uint m1 = output_meta.words[1];
//   		uint m2 = output_meta.words[2];
//   		uint m3 = output_meta.words[3];
//   		uint m4 = output_meta.words[4];
//   		uint m5 = output_meta.words[5];
//   		uint m6 = output_meta.words[6];
//   		uint m7 = output_meta.words[7];
//   		scratch.words[0] = m0;
//   		scratch.words[1] = m1;
//   		scratch.words[2] = m2;
//   		scratch.words[3] = m3;
//   		scratch.words[4] = m4;
//   		scratch.words[5] = m5;
//   		scratch.words[6] = m6;
//   		scratch.words[7] = m7;
//   		meta0 = m0;
//   		if (m3 != 0u) {
//   			initial_fault |= SOURCE_FAULT;
//   		}
//   		if ((uint(m0 > d.capacity) | uint(m4 != d.capacity)) != 0u) {
//   			initial_fault |= COUNT_FAULT;
//   		}
//   		if ((m1 | m2 | (m5 ^ expected_profile) | (m6 ^ d.sequence_low) | (m7 ^ d.sequence_high)) != 0u) {
//   			initial_fault |= META_FAULT;
//   		}
//   	}
//
//   	if (source_accessor.x >= d.source_count_words) {
//   		initial_fault |= SOURCE_FAULT;
//   	} else if (U32Read(d.source_count_addr).words[source_accessor.x] != meta0) {
//   		initial_fault |= COUNT_FAULT;
//   	}
//
//   	if (source_gate_words.x >= d.source_gate0_words) {
//   		initial_fault |= SOURCE_FAULT;
//   	} else if (U32Read(d.source_gate0_addr).words[source_gate_words.x] != 0u) {
//   		initial_fault |= SOURCE_FAULT;
//   	}
//   	if (source_gate_words.y >= d.source_gate1_words) {
//   		initial_fault |= SOURCE_FAULT;
//   	} else if (U32Read(d.source_gate1_addr).words[source_gate_words.y] != 0u) {
//   		initial_fault |= SOURCE_FAULT;
//   	}
//   	if (source_gate_words.z >= d.source_gate2_words) {
//   		initial_fault |= SOURCE_FAULT;
//   	} else if (U32Read(d.source_gate2_addr).words[source_gate_words.z] != 0u) {
//   		initial_fault |= SOURCE_FAULT;
//   	}
//   	if (source_gate_words.w >= d.source_gate3_words) {
//   		initial_fault |= SOURCE_FAULT;
//   	} else if (U32Read(d.source_gate3_addr).words[source_gate_words.w] != 0u) {
//   		initial_fault |= SOURCE_FAULT;
//   	}
//
//   	bool check_prev = is_indexed144 ? (options.x == 1u) : (options.x != 0u);
//
//   	uint profile_bad;
//   	if (is_indexed144) {
//   		profile_bad = options.y | options.z;
//   	} else {
//   		uint aux_bad = uint(aux_enabled ? (options.y != 1u) : (options.y != 0u));
//   		uint multi_mesh_bad = uint(mesh_variant_count != 0u) &
//   				(uint(is_instance64) | uint(mesh_variant_count < 2u) | uint(mesh_variant_count > MAX_MESH_VARIANTS) |
//   						uint(d.surface_count < mesh_variant_count) | uint(d.scratch_words < 32u));
//   		profile_bad = aux_bad | uint(options.y > 1u) | multi_mesh_bad;
//   	}
//
//   	uint hdr_bad = (uint(motion_disabled) & uint(options.x != 0u)) |
//   			source_accessor.y | source_accessor.z |
//   			uint(source_accessor.w < 1u) | uint(source_accessor.w > 2u) |
//   			uint(options.x > 1u) | profile_bad | (options.w & ~SOFT_BOUNDS_CULL_FLAG) |
//   			bounds_shape_bad(proof_hdr.current_decl_min, proof_hdr.current_decl_max, true) |
//   			(check_prev ? bounds_shape_bad(proof_hdr.previous_decl_min, proof_hdr.previous_decl_max, true) : 0u) |
//   			bounds_shape_bad(proof_hdr.cull_min, proof_hdr.cull_max, true);
//   	if (hdr_bad != 0u) {
//   		initial_fault |= META_FAULT;
//   	}
//
//   	uint inv_bad = 0u;
//   	for (uint row = 0u; row < 3u; row++) {
//   		inv_bad |= finite_vec4_bad(proof_hdr.current_host_inverse_rows[row]);
//   		if (check_prev) {
//   			inv_bad |= finite_vec4_bad(proof_hdr.previous_host_inverse_rows[row]);
//   		}
//   	}
//   	if (inv_bad != 0u) {
//   		initial_fault |= NUMERIC_FAULT;
//   	}
//
//   	uint surf_loop_count = min(min(d.surface_count, EXTERNAL_MAX_SURFACES), d.proof_surfaces_len);
//   	if (is_indexed144) {
//   		ProofIndexed144Buf proof_idx = ProofIndexed144Buf(d.proof_addr);
//   		for (uint i = 0u; i < surf_loop_count; i++) {
//   			RibbonSurfaceProof bound = proof_idx.surfaces[i];
//   			uint bad = bounds_shape_bad(bound.current_displacement_min, bound.current_displacement_max, false) |
//   					(check_prev ? bounds_shape_bad(bound.previous_displacement_min, bound.previous_displacement_max, false) : 0u) |
//   					(bound.command.x ^ 1u) | (bound.command.y ^ INDICES_PER_SEGMENT) | bound.command.z | bound.command.w;
//   			if (bad != 0u) {
//   				initial_fault |= META_FAULT;
//   			}
//   		}
//   	} else {
//   		ProofInstanceBuf proof_inst = ProofInstanceBuf(d.proof_addr);
//   		uint surface_mesh_mask = 0u;
//   		for (uint i = 0u; i < surf_loop_count; i++) {
//   			SurfaceProof bound = proof_inst.surfaces[i];
//   			uint invalid_mesh_index = mesh_variant_count != 0u ? uint(bound.command.z >= mesh_variant_count) : uint(bound.command.z != 0u);
//   			uint bad = bounds_shape_bad(bound.current_mesh_min, bound.current_mesh_max, false) |
//   					(check_prev ? bounds_shape_bad(bound.previous_mesh_min, bound.previous_mesh_max, false) : 0u) |
//   					bounds_shape_bad(bound.current_displacement_min, bound.current_displacement_max, false) |
//   					(check_prev ? bounds_shape_bad(bound.previous_displacement_min, bound.previous_displacement_max, false) : 0u) |
//   					uint(bound.command.x > 1u) | uint(bound.command.y == 0u) | invalid_mesh_index | bound.command.w;
//   			if (bad != 0u) {
//   				initial_fault |= META_FAULT;
//   			} else if (mesh_variant_count != 0u && mesh_variant_count <= MAX_MESH_VARIANTS) {
//   				surface_mesh_mask |= (1u << bound.command.z);
//   			}
//   		}
//   		if (mesh_variant_count >= 2u && mesh_variant_count <= MAX_MESH_VARIANTS &&
//   				surface_mesh_mask != ((1u << mesh_variant_count) - 1u)) {
//   			initial_fault |= META_FAULT;
//   		}
//   	}
//
//   	scratch.words[10] = initial_fault;
//   	uint fault_bits = initial_fault;
//   	uint fault_ordinal = (initial_fault != 0u) ? 0u : 0xffffffffu;
//
//   	if (!valid_surface_span || (!is_indexed144 && mesh_variant_count != 0u && d.scratch_words < 32u)) {
//   		fault_bits |= META_FAULT;
//   		fault_ordinal = 0u;
//   	}
//   	if (!is_indexed144 && fault_bits == 0u && mesh_variant_count != 0u && meta0 != 0u) {
//   		uint total_mesh_count = 0u;
//   		uint expected_next = 0u;
//   		for (uint m = 0u; m < mesh_variant_count; m++) {
//   			uint m_cnt = scratch.words[MESH_COUNT_OFFSET + m];
//   			uint m_first = scratch.words[MESH_FIRST_OFFSET + m];
//   			if (m_cnt > 0u) {
//   				if (m_first != expected_next || m_cnt > meta0 - expected_next) {
//   					fault_bits |= META_FAULT;
//   					fault_ordinal = 0u;
//   					break;
//   				}
//   				expected_next += m_cnt;
//   			}
//   			total_mesh_count += m_cnt;
//   		}
//   		if (total_mesh_count != meta0) {
//   			fault_bits |= META_FAULT;
//   			fault_ordinal = 0u;
//   		}
//   	}
//
//   	scratch.words[8] = fault_bits;
//   	scratch.words[9] = fault_ordinal;
//
//   	status.words[0] = fault_bits;
//   	status.words[1] = (fault_bits == 0u) ? meta0 : 0u;
//   	status.words[2] = 0u;
//   	status.words[3] = 0u;
//   	status.words[4] = d.sequence_low;
//   	status.words[5] = d.sequence_high;
//   	status.words[6] = is_indexed144 ? 2u : 1u;
//   	status.words[7] = 0u;
//
//   	uint clear_words = min(EXTERNAL_MAX_SURFACES * 5u, d.commands_words);
//   	for (uint i = 0u; i < clear_words; i++) {
//   		commands.words[i] = 0u;
//   	}
//
//   	if (fault_bits == 0u && meta0 != 0u) {
//   		if (is_indexed144) {
//   			for (uint i = 0u; i < d.surface_count; i++) {
//   				commands.words[i * 5u + 0u] = meta0 * INDICES_PER_SEGMENT;
//   				commands.words[i * 5u + 1u] = 1u;
//   				commands.words[i * 5u + 2u] = 0u;
//   				commands.words[i * 5u + 3u] = 0u;
//   				commands.words[i * 5u + 4u] = 0u;
//   			}
//   		} else {
//   			ProofInstanceBuf proof_inst = ProofInstanceBuf(d.proof_addr);
//   			for (uint i = 0u; i < d.surface_count; i++) {
//   				uvec4 cmd = proof_inst.surfaces[i].command;
//   				uint m = cmd.z;
//   				uint cnt = (mesh_variant_count != 0u) ? scratch.words[MESH_COUNT_OFFSET + m] : meta0;
//   				uint first = (mesh_variant_count != 0u) ? scratch.words[MESH_FIRST_OFFSET + m] : 0u;
//   				if (cnt > 0u) {
//   					commands.words[i * 5u] = cmd.y;
//   					commands.words[i * 5u + 1u] = cnt;
//   					if (cmd.x != 0u) {
//   						commands.words[i * 5u + 4u] = first;
//   					} else {
//   						commands.words[i * 5u + 3u] = first;
//   					}
//   				}
//   			}
//   		}
//   	}
//   }
static const uint32_t kBdaParticlesExternalGuardFusedSpv[7375] = {
	0x07230203u, 0x00010300u, 0x0008000bu, 0x000009f2u, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
	0x000014e3u, 0x0009000au, 0x5f565053u, 0x5f52484bu, 0x73796870u, 0x6c616369u, 0x6f74735fu, 0x65676172u,
	0x6675625fu, 0x00726566u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u,
	0x0003000eu, 0x000014e4u, 0x00000001u, 0x0006000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u,
	0x00000086u, 0x00060010u, 0x00000004u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00040047u,
	0x00000086u, 0x0000000bu, 0x0000001cu, 0x00030047u, 0x0000008cu, 0x00000002u, 0x00050048u, 0x0000008cu,
	0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000008cu, 0x00000001u, 0x00000023u, 0x00000008u,
	0x00050048u, 0x0000008cu, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00050048u, 0x000000a0u, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00050048u, 0x000000a0u, 0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u,
	0x000000a0u, 0x00000002u, 0x00000023u, 0x00000010u, 0x00050048u, 0x000000a0u, 0x00000003u, 0x00000023u,
	0x00000018u, 0x00050048u, 0x000000a0u, 0x00000004u, 0x00000023u, 0x00000020u, 0x00050048u, 0x000000a0u,
	0x00000005u, 0x00000023u, 0x00000028u, 0x00050048u, 0x000000a0u, 0x00000006u, 0x00000023u, 0x00000030u,
	0x00050048u, 0x000000a0u, 0x00000007u, 0x00000023u, 0x00000038u, 0x00050048u, 0x000000a0u, 0x00000008u,
	0x00000023u, 0x00000040u, 0x00050048u, 0x000000a0u, 0x00000009u, 0x00000023u, 0x00000048u, 0x00050048u,
	0x000000a0u, 0x0000000au, 0x00000023u, 0x00000050u, 0x00050048u, 0x000000a0u, 0x0000000bu, 0x00000023u,
	0x00000054u, 0x00050048u, 0x000000a0u, 0x0000000cu, 0x00000023u, 0x00000058u, 0x00050048u, 0x000000a0u,
	0x0000000du, 0x00000023u, 0x0000005cu, 0x00050048u, 0x000000a0u, 0x0000000eu, 0x00000023u, 0x00000060u,
	0x00050048u, 0x000000a0u, 0x0000000fu, 0x00000023u, 0x00000064u, 0x00050048u, 0x000000a0u, 0x00000010u,
	0x00000023u, 0x00000068u, 0x00050048u, 0x000000a0u, 0x00000011u, 0x00000023u, 0x0000006cu, 0x00050048u,
	0x000000a0u, 0x00000012u, 0x00000023u, 0x00000070u, 0x00050048u, 0x000000a0u, 0x00000013u, 0x00000023u,
	0x00000074u, 0x00050048u, 0x000000a0u, 0x00000014u, 0x00000023u, 0x00000078u, 0x00050048u, 0x000000a0u,
	0x00000015u, 0x00000023u, 0x0000007cu, 0x00050048u, 0x000000a0u, 0x00000016u, 0x00000023u, 0x00000080u,
	0x00050048u, 0x000000a0u, 0x00000017u, 0x00000023u, 0x00000084u, 0x00050048u, 0x000000a0u, 0x00000018u,
	0x00000023u, 0x00000088u, 0x00050048u, 0x000000a0u, 0x00000019u, 0x00000023u, 0x0000008cu, 0x00040047u,
	0x000000a1u, 0x00000006u, 0x00000090u, 0x00030047u, 0x000000a2u, 0x00000002u, 0x00040048u, 0x000000a2u,
	0x00000000u, 0x00000018u, 0x00050048u, 0x000000a2u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u,
	0x00000120u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000121u, 0x00000002u, 0x00050048u, 0x00000121u,
	0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000130u, 0x00000006u, 0x00000010u, 0x00040047u,
	0x00000131u, 0x00000006u, 0x00000010u, 0x00030047u, 0x00000132u, 0x00000002u, 0x00040048u, 0x00000132u,
	0x00000000u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040048u,
	0x00000132u, 0x00000001u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000001u, 0x00000023u, 0x00000010u,
	0x00040048u, 0x00000132u, 0x00000002u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000002u, 0x00000023u,
	0x00000020u, 0x00040048u, 0x00000132u, 0x00000003u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000003u,
	0x00000023u, 0x00000030u, 0x00040048u, 0x00000132u, 0x00000004u, 0x00000018u, 0x00050048u, 0x00000132u,
	0x00000004u, 0x00000023u, 0x00000040u, 0x00040048u, 0x00000132u, 0x00000005u, 0x00000018u, 0x00050048u,
	0x00000132u, 0x00000005u, 0x00000023u, 0x00000050u, 0x00040048u, 0x00000132u, 0x00000006u, 0x00000018u,
	0x00050048u, 0x00000132u, 0x00000006u, 0x00000023u, 0x00000060u, 0x00040048u, 0x00000132u, 0x00000007u,
	0x00000018u, 0x00050048u, 0x00000132u, 0x00000007u, 0x00000023u, 0x00000090u, 0x00040048u, 0x00000132u,
	0x00000008u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000008u, 0x00000023u, 0x000000c0u, 0x00040048u,
	0x00000132u, 0x00000009u, 0x00000018u, 0x00050048u, 0x00000132u, 0x00000009u, 0x00000023u, 0x000000d0u,
	0x00040048u, 0x00000132u, 0x0000000au, 0x00000018u, 0x00050048u, 0x00000132u, 0x0000000au, 0x00000023u,
	0x000000e0u, 0x00040047u, 0x000001d2u, 0x00000006u, 0x00000004u, 0x00030047u, 0x000001d3u, 0x00000002u,
	0x00040048u, 0x000001d3u, 0x00000000u, 0x00000018u, 0x00050048u, 0x000001d3u, 0x00000000u, 0x00000023u,
	0x00000000u, 0x00040047u, 0x00000377u, 0x00000006u, 0x00000010u, 0x00050048u, 0x00000378u, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00050048u, 0x00000378u, 0x00000001u, 0x00000023u, 0x00000010u, 0x00050048u,
	0x00000378u, 0x00000002u, 0x00000023u, 0x00000020u, 0x00050048u, 0x00000378u, 0x00000003u, 0x00000023u,
	0x00000030u, 0x00050048u, 0x00000378u, 0x00000004u, 0x00000023u, 0x00000040u, 0x00040047u, 0x00000379u,
	0x00000006u, 0x00000050u, 0x00030047u, 0x0000037au, 0x00000002u, 0x00040048u, 0x0000037au, 0x00000000u,
	0x00000018u, 0x00050048u, 0x0000037au, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040048u, 0x0000037au,
	0x00000001u, 0x00000018u, 0x00050048u, 0x0000037au, 0x00000001u, 0x00000023u, 0x000000f0u, 0x00040047u,
	0x000003ccu, 0x00000006u, 0x00000010u, 0x00050048u, 0x000003cdu, 0x00000000u, 0x00000023u, 0x00000000u,
	0x00050048u, 0x000003cdu, 0x00000001u, 0x00000023u, 0x00000010u, 0x00050048u, 0x000003cdu, 0x00000002u,
	0x00000023u, 0x00000020u, 0x00050048u, 0x000003cdu, 0x00000003u, 0x00000023u, 0x00000030u, 0x00050048u,
	0x000003cdu, 0x00000004u, 0x00000023u, 0x00000040u, 0x00050048u, 0x000003cdu, 0x00000005u, 0x00000023u,
	0x00000050u, 0x00050048u, 0x000003cdu, 0x00000006u, 0x00000023u, 0x00000060u, 0x00050048u, 0x000003cdu,
	0x00000007u, 0x00000023u, 0x00000070u, 0x00050048u, 0x000003cdu, 0x00000008u, 0x00000023u, 0x00000080u,
	0x00040047u, 0x000003ceu, 0x00000006u, 0x00000090u, 0x00030047u, 0x000003cfu, 0x00000002u, 0x00040048u,
	0x000003cfu, 0x00000000u, 0x00000018u, 0x00050048u, 0x000003cfu, 0x00000000u, 0x00000023u, 0x00000000u,
	0x00040048u, 0x000003cfu, 0x00000001u, 0x00000018u, 0x00050048u, 0x000003cfu, 0x00000001u, 0x00000023u,
	0x000000f0u, 0x00040047u, 0x00000591u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u,
	0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u,
	0x00000003u, 0x00040015u, 0x00000009u, 0x00000020u, 0x00000000u, 0x00040017u, 0x0000000eu, 0x00000006u,
	0x00000004u, 0x00040020u, 0x0000000fu, 0x00000007u, 0x0000000eu, 0x00020014u, 0x00000014u, 0x00040017u,
	0x0000001cu, 0x00000009u, 0x00000003u, 0x0004002bu, 0x00000009u, 0x00000021u, 0x7fffffffu, 0x0006002cu,
	0x0000001cu, 0x00000022u, 0x00000021u, 0x00000021u, 0x00000021u, 0x0004002bu, 0x00000009u, 0x00000025u,
	0x7f800000u, 0x0006002cu, 0x0000001cu, 0x00000026u, 0x00000025u, 0x00000025u, 0x00000025u, 0x00040017u,
	0x00000027u, 0x00000014u, 0x00000003u, 0x0004002bu, 0x00000009u, 0x0000002bu, 0x00000000u, 0x0004002bu,
	0x00000009u, 0x0000002cu, 0x00000001u, 0x0006002cu, 0x0000001cu, 0x0000002fu, 0x0000002cu, 0x0000002cu,
	0x0000002cu, 0x0004002bu, 0x00000009u, 0x00000031u, 0x007fffffu, 0x0006002cu, 0x0000001cu, 0x00000032u,
	0x00000031u, 0x00000031u, 0x00000031u, 0x00040017u, 0x0000003au, 0x00000009u, 0x00000004u, 0x00040020u,
	0x0000003bu, 0x00000007u, 0x0000003au, 0x0007002cu, 0x0000003au, 0x0000003fu, 0x00000021u, 0x00000021u,
	0x00000021u, 0x00000021u, 0x0007002cu, 0x0000003au, 0x00000042u, 0x00000025u, 0x00000025u, 0x00000025u,
	0x00000025u, 0x00040017u, 0x00000043u, 0x00000014u, 0x00000004u, 0x0007002cu, 0x0000003au, 0x00000049u,
	0x0000002cu, 0x0000002cu, 0x0000002cu, 0x0000002cu, 0x0007002cu, 0x0000003au, 0x0000004bu, 0x00000031u,
	0x00000031u, 0x00000031u, 0x00000031u, 0x00040020u, 0x00000053u, 0x00000007u, 0x00000009u, 0x0004002bu,
	0x00000009u, 0x00000074u, 0x00000003u, 0x00040020u, 0x00000075u, 0x00000007u, 0x00000006u, 0x00040020u,
	0x00000085u, 0x00000001u, 0x0000001cu, 0x0004003bu, 0x00000085u, 0x00000086u, 0x00000001u, 0x00040020u,
	0x00000087u, 0x00000001u, 0x00000009u, 0x00040017u, 0x0000008bu, 0x00000009u, 0x00000002u, 0x0005001eu,
	0x0000008cu, 0x0000008bu, 0x00000009u, 0x00000009u, 0x00040020u, 0x0000008du, 0x00000009u, 0x0000008cu,
	0x0004003bu, 0x0000008du, 0x0000008eu, 0x00000009u, 0x00040015u, 0x0000008fu, 0x00000020u, 0x00000001u,
	0x0004002bu, 0x0000008fu, 0x00000090u, 0x00000001u, 0x00040020u, 0x00000091u, 0x00000009u, 0x00000009u,
	0x0004002bu, 0x0000008fu, 0x0000009bu, 0x00000000u, 0x00040020u, 0x0000009cu, 0x00000009u, 0x0000008bu,
	0x00030027u, 0x0000009fu, 0x000014e5u, 0x001c001eu, 0x000000a0u, 0x0000008bu, 0x0000008bu, 0x0000008bu,
	0x0000008bu, 0x0000008bu, 0x0000008bu, 0x0000008bu, 0x0000008bu, 0x0000008bu, 0x0000008bu, 0x00000009u,
	0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u,
	0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x00000009u, 0x0003001du,
	0x000000a1u, 0x000000a0u, 0x0003001eu, 0x000000a2u, 0x000000a1u, 0x00040020u, 0x0000009fu, 0x000014e5u,
	0x000000a2u, 0x00040020u, 0x000000a5u, 0x000014e5u, 0x000000a0u, 0x0004002bu, 0x0000008fu, 0x000000aeu,
	0x00000002u, 0x0004002bu, 0x0000008fu, 0x000000b1u, 0x00000003u, 0x0004002bu, 0x0000008fu, 0x000000b4u,
	0x00000004u, 0x0004002bu, 0x0000008fu, 0x000000b7u, 0x00000005u, 0x0004002bu, 0x0000008fu, 0x000000bau,
	0x00000006u, 0x0004002bu, 0x0000008fu, 0x000000bdu, 0x00000007u, 0x0004002bu, 0x0000008fu, 0x000000c0u,
	0x00000008u, 0x0004002bu, 0x0000008fu, 0x000000c3u, 0x00000009u, 0x0004002bu, 0x0000008fu, 0x000000c6u,
	0x0000000au, 0x0004002bu, 0x0000008fu, 0x000000c9u, 0x0000000bu, 0x0004002bu, 0x0000008fu, 0x000000ccu,
	0x0000000cu, 0x0004002bu, 0x00000009u, 0x000000f7u, 0x00000010u, 0x0004002bu, 0x00000009u, 0x000000feu,
	0x00000008u, 0x0004002bu, 0x00000009u, 0x0000010cu, 0x00000002u, 0x0004002bu, 0x00000009u, 0x00000112u,
	0x00000004u, 0x00030027u, 0x0000011fu, 0x000014e5u, 0x0003001du, 0x00000120u, 0x00000009u, 0x0003001eu,
	0x00000121u, 0x00000120u, 0x00040020u, 0x0000011fu, 0x000014e5u, 0x00000121u, 0x00030027u, 0x0000012fu,
	0x000014e5u, 0x0004001cu, 0x00000130u, 0x0000000eu, 0x00000074u, 0x0004001cu, 0x00000131u, 0x0000000eu,
	0x00000074u, 0x000d001eu, 0x00000132u, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu,
	0x0000000eu, 0x00000130u, 0x00000131u, 0x0000003au, 0x0000003au, 0x0000003au, 0x00040020u, 0x0000012fu,
	0x000014e5u, 0x00000132u, 0x00040020u, 0x00000142u, 0x000014e5u, 0x00000009u, 0x0004002bu, 0x00000009u,
	0x00000147u, 0xffffffffu, 0x00040020u, 0x0000014fu, 0x000014e5u, 0x0000003au, 0x0004002bu, 0x00000009u,
	0x0000016cu, 0x00000020u, 0x0004002bu, 0x00000009u, 0x0000017du, 0x00000018u, 0x0004002bu, 0x00000009u,
	0x0000018au, 0x00000800u, 0x0004002bu, 0x00000009u, 0x00000192u, 0x00000005u, 0x0004002bu, 0x00000009u,
	0x000001adu, 0x00040000u, 0x0004002bu, 0x00000009u, 0x000001aeu, 0x00100000u, 0x0004002bu, 0x00000009u,
	0x000001c5u, 0x00000006u, 0x00030027u, 0x000001d1u, 0x000014e5u, 0x0003001du, 0x000001d2u, 0x00000009u,
	0x0003001eu, 0x000001d3u, 0x000001d2u, 0x00040020u, 0x000001d1u, 0x000014e5u, 0x000001d3u, 0x0004002bu,
	0x00000009u, 0x00000315u, 0xfffffffeu, 0x00040020u, 0x0000031cu, 0x000014e5u, 0x0000000eu, 0x00030027u,
	0x00000375u, 0x000014e5u, 0x0004002bu, 0x00000009u, 0x00000376u, 0x0000000fu, 0x0004001cu, 0x00000377u,
	0x0000000eu, 0x00000376u, 0x0007001eu, 0x00000378u, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu,
	0x0000003au, 0x0003001du, 0x00000379u, 0x00000378u, 0x0004001eu, 0x0000037au, 0x00000377u, 0x00000379u,
	0x00040020u, 0x00000375u, 0x000014e5u, 0x0000037au, 0x00040020u, 0x0000038eu, 0x000014e5u, 0x00000378u,
	0x00030027u, 0x000003cbu, 0x000014e5u, 0x0004001cu, 0x000003ccu, 0x0000000eu, 0x00000376u, 0x000b001eu,
	0x000003cdu, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x0000000eu,
	0x0000000eu, 0x0000003au, 0x0003001du, 0x000003ceu, 0x000003cdu, 0x0004001eu, 0x000003cfu, 0x000003ccu,
	0x000003ceu, 0x00040020u, 0x000003cbu, 0x000014e5u, 0x000003cfu, 0x00040020u, 0x000003e4u, 0x000014e5u,
	0x000003cdu, 0x0004002bu, 0x00000009u, 0x000004f7u, 0x00002800u, 0x0004002bu, 0x00000009u, 0x00000590u,
	0x00000040u, 0x0006002cu, 0x0000001cu, 0x00000591u, 0x00000590u, 0x0000002cu, 0x0000002cu, 0x00040020u,
	0x00000990u, 0x000014e5u, 0x0000008bu, 0x0004002bu, 0x00000009u, 0x0000099fu, 0x00000007u, 0x0004002bu,
	0x00000009u, 0x000009a4u, 0x00000009u, 0x0004002bu, 0x00000009u, 0x000009a7u, 0x0000000au, 0x0004002bu,
	0x00000009u, 0x000009aau, 0x0000000bu, 0x0004002bu, 0x00000009u, 0x000009adu, 0x0000000cu, 0x0004002bu,
	0x00000009u, 0x000009b0u, 0x0000000du, 0x0004002bu, 0x00000009u, 0x000009b3u, 0x0000000eu, 0x0004002bu,
	0x00000009u, 0x000009bau, 0x00000011u, 0x0004002bu, 0x00000009u, 0x000009bdu, 0x00000012u, 0x0004002bu,
	0x00000009u, 0x000009c0u, 0x00000013u, 0x0004002bu, 0x00000009u, 0x000009c3u, 0x00000014u, 0x0004002bu,
	0x00000009u, 0x000009c6u, 0x00000015u, 0x0004002bu, 0x00000009u, 0x000009c9u, 0x00000016u, 0x0004002bu,
	0x00000009u, 0x000009ccu, 0x00000017u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
	0x000200f8u, 0x00000005u, 0x0004003bu, 0x0000003bu, 0x000008c6u, 0x00000007u, 0x0004003bu, 0x0000003bu,
	0x000008b9u, 0x00000007u, 0x0004003bu, 0x0000003bu, 0x0000014du, 0x00000007u, 0x0004003bu, 0x0000003bu,
	0x00000152u, 0x00000007u, 0x0004003bu, 0x0000003bu, 0x00000156u, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x0000031bu, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x0000031fu, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x0000032bu, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x0000032eu, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x00000338u, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x0000033bu, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x0000039du, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x000003a0u, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x000003a9u, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x000003acu, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x0000040bu, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x0000040eu, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x00000417u, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x0000041au, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x00000422u, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x00000425u, 0x00000007u, 0x0004003bu, 0x0000000fu,
	0x0000042fu, 0x00000007u, 0x0004003bu, 0x0000000fu, 0x00000432u, 0x00000007u, 0x0004003bu, 0x0000003bu,
	0x00000549u, 0x00000007u, 0x000300f7u, 0x00000592u, 0x00000000u, 0x000300fbu, 0x0000002bu, 0x00000593u,
	0x000200f8u, 0x00000593u, 0x00050041u, 0x00000087u, 0x00000088u, 0x00000086u, 0x0000002bu, 0x0004003du,
	0x00000009u, 0x00000089u, 0x00000088u, 0x00050041u, 0x00000091u, 0x00000092u, 0x0000008eu, 0x00000090u,
	0x0004003du, 0x00000009u, 0x00000093u, 0x00000092u, 0x000500aeu, 0x00000014u, 0x00000094u, 0x00000089u,
	0x00000093u, 0x000300f7u, 0x00000096u, 0x00000000u, 0x000400fau, 0x00000094u, 0x00000095u, 0x00000096u,
	0x000200f8u, 0x00000095u, 0x000200f9u, 0x00000592u, 0x000200f8u, 0x00000096u, 0x00050041u, 0x0000009cu,
	0x0000009du, 0x0000008eu, 0x0000009bu, 0x0004003du, 0x0000008bu, 0x0000009eu, 0x0000009du, 0x0004007cu,
	0x0000009fu, 0x000000a3u, 0x0000009eu, 0x00060041u, 0x000000a5u, 0x000000a6u, 0x000000a3u, 0x0000009bu,
	0x00000089u, 0x00050041u, 0x00000990u, 0x00000991u, 0x000000a6u, 0x0000002bu, 0x0006003du, 0x0000008bu,
	0x00000992u, 0x00000991u, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u, 0x00000993u, 0x000000a6u,
	0x0000002cu, 0x0006003du, 0x0000008bu, 0x00000994u, 0x00000993u, 0x00000002u, 0x00000008u, 0x00050041u,
	0x00000990u, 0x00000995u, 0x000000a6u, 0x0000010cu, 0x0006003du, 0x0000008bu, 0x00000996u, 0x00000995u,
	0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u, 0x00000997u, 0x000000a6u, 0x00000074u, 0x0006003du,
	0x0000008bu, 0x00000998u, 0x00000997u, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u, 0x00000999u,
	0x000000a6u, 0x00000112u, 0x0006003du, 0x0000008bu, 0x0000099au, 0x00000999u, 0x00000002u, 0x00000008u,
	0x00050041u, 0x00000990u, 0x0000099bu, 0x000000a6u, 0x00000192u, 0x0006003du, 0x0000008bu, 0x0000099cu,
	0x0000099bu, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u, 0x0000099du, 0x000000a6u, 0x000001c5u,
	0x0006003du, 0x0000008bu, 0x0000099eu, 0x0000099du, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u,
	0x000009a0u, 0x000000a6u, 0x0000099fu, 0x0006003du, 0x0000008bu, 0x000009a1u, 0x000009a0u, 0x00000002u,
	0x00000008u, 0x00050041u, 0x00000990u, 0x000009a2u, 0x000000a6u, 0x000000feu, 0x0006003du, 0x0000008bu,
	0x000009a3u, 0x000009a2u, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000990u, 0x000009a5u, 0x000000a6u,
	0x000009a4u, 0x0006003du, 0x0000008bu, 0x000009a6u, 0x000009a5u, 0x00000002u, 0x00000008u, 0x00050041u,
	0x00000142u, 0x000009a8u, 0x000000a6u, 0x000009a7u, 0x0006003du, 0x00000009u, 0x000009a9u, 0x000009a8u,
	0x00000002u, 0x00000008u, 0x00050041u, 0x00000142u, 0x000009abu, 0x000000a6u, 0x000009aau, 0x0006003du,
	0x00000009u, 0x000009acu, 0x000009abu, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000142u, 0x000009aeu,
	0x000000a6u, 0x000009adu, 0x0006003du, 0x00000009u, 0x000009afu, 0x000009aeu, 0x00000002u, 0x00000008u,
	0x00050041u, 0x00000142u, 0x000009b1u, 0x000000a6u, 0x000009b0u, 0x0006003du, 0x00000009u, 0x000009b2u,
	0x000009b1u, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000142u, 0x000009b4u, 0x000000a6u, 0x000009b3u,
	0x0006003du, 0x00000009u, 0x000009b5u, 0x000009b4u, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000142u,
	0x000009b6u, 0x000000a6u, 0x00000376u, 0x0006003du, 0x00000009u, 0x000009b7u, 0x000009b6u, 0x00000002u,
	0x00000004u, 0x00050041u, 0x00000142u, 0x000009b8u, 0x000000a6u, 0x000000f7u, 0x0006003du, 0x00000009u,
	0x000009b9u, 0x000009b8u, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000142u, 0x000009bbu, 0x000000a6u,
	0x000009bau, 0x0006003du, 0x00000009u, 0x000009bcu, 0x000009bbu, 0x00000002u, 0x00000004u, 0x00050041u,
	0x00000142u, 0x000009beu, 0x000000a6u, 0x000009bdu, 0x0006003du, 0x00000009u, 0x000009bfu, 0x000009beu,
	0x00000002u, 0x00000008u, 0x00050041u, 0x00000142u, 0x000009c1u, 0x000000a6u, 0x000009c0u, 0x0006003du,
	0x00000009u, 0x000009c2u, 0x000009c1u, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000142u, 0x000009c4u,
	0x000000a6u, 0x000009c3u, 0x0006003du, 0x00000009u, 0x000009c5u, 0x000009c4u, 0x00000002u, 0x00000008u,
	0x00050041u, 0x00000142u, 0x000009c7u, 0x000000a6u, 0x000009c6u, 0x0006003du, 0x00000009u, 0x000009c8u,
	0x000009c7u, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000142u, 0x000009cau, 0x000000a6u, 0x000009c9u,
	0x0006003du, 0x00000009u, 0x000009cbu, 0x000009cau, 0x00000002u, 0x00000008u, 0x00050041u, 0x00000142u,
	0x000009cdu, 0x000000a6u, 0x000009ccu, 0x0006003du, 0x00000009u, 0x000009ceu, 0x000009cdu, 0x00000002u,
	0x00000004u, 0x00050041u, 0x00000142u, 0x000009cfu, 0x000000a6u, 0x0000017du, 0x0006003du, 0x00000009u,
	0x000009d0u, 0x000009cfu, 0x00000002u, 0x00000008u, 0x000500b0u, 0x00000014u, 0x000000f8u, 0x000009bcu,
	0x000000f7u, 0x000400a8u, 0x00000014u, 0x000000f9u, 0x000000f8u, 0x000300f7u, 0x000000fbu, 0x00000000u,
	0x000400fau, 0x000000f9u, 0x000000fau, 0x000000fbu, 0x000200f8u, 0x000000fau, 0x000500b0u, 0x00000014u,
	0x000000ffu, 0x000009bfu, 0x000000feu, 0x000200f9u, 0x000000fbu, 0x000200f8u, 0x000000fbu, 0x000700f5u,
	0x00000014u, 0x00000100u, 0x000000f8u, 0x00000096u, 0x000000ffu, 0x000000fau, 0x000300f7u, 0x00000102u,
	0x00000000u, 0x000400fau, 0x00000100u, 0x00000101u, 0x00000102u, 0x000200f8u, 0x00000101u, 0x000200f9u,
	0x00000592u, 0x000200f8u, 0x00000102u, 0x000500c7u, 0x00000009u, 0x00000107u, 0x000009d0u, 0x0000002cu,
	0x000500abu, 0x00000014u, 0x00000108u, 0x00000107u, 0x0000002bu, 0x000500c7u, 0x00000009u, 0x0000010du,
	0x000009d0u, 0x0000010cu, 0x000500abu, 0x00000014u, 0x0000010eu, 0x0000010du, 0x0000002bu, 0x000500c7u,
	0x00000009u, 0x00000113u, 0x000009d0u, 0x00000112u, 0x000500abu, 0x00000014u, 0x00000114u, 0x00000113u,
	0x0000002bu, 0x000500c7u, 0x00000009u, 0x00000118u, 0x000009d0u, 0x000000feu, 0x000500abu, 0x00000014u,
	0x00000119u, 0x00000118u, 0x0000002bu, 0x000500c7u, 0x00000009u, 0x0000011du, 0x000009d0u, 0x000000f7u,
	0x000500abu, 0x00000014u, 0x0000011eu, 0x0000011du, 0x0000002bu, 0x0004007cu, 0x0000011fu, 0x00000126u,
	0x000009a1u, 0x0004007cu, 0x0000011fu, 0x0000012au, 0x000009a3u, 0x0004007cu, 0x0000011fu, 0x0000012eu,
	0x000009a6u, 0x0004007cu, 0x0000012fu, 0x00000137u, 0x0000099eu, 0x000200f9u, 0x00000139u, 0x000200f8u,
	0x00000139u, 0x000700f5u, 0x00000009u, 0x000008cdu, 0x0000002bu, 0x00000102u, 0x00000145u, 0x0000013au,
	0x000500b0u, 0x00000014u, 0x0000013fu, 0x000008cdu, 0x000000f7u, 0x000400f6u, 0x0000013bu, 0x0000013au,
	0x00000000u, 0x000400fau, 0x0000013fu, 0x0000013au, 0x0000013bu, 0x000200f8u, 0x0000013au, 0x00060041u,
	0x00000142u, 0x00000143u, 0x00000126u, 0x0000009bu, 0x000008cdu, 0x0005003eu, 0x00000143u, 0x0000002bu,
	0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x00000145u, 0x000008cdu, 0x00000090u, 0x000200f9u,
	0x00000139u, 0x000200f8u, 0x0000013bu, 0x00060041u, 0x00000142u, 0x00000148u, 0x00000126u, 0x0000009bu,
	0x000000c3u, 0x0005003eu, 0x00000148u, 0x00000147u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x0000014cu, 0x00000126u, 0x0000009bu, 0x000000c9u, 0x0005003eu, 0x0000014cu, 0x000009ceu, 0x00000002u,
	0x00000004u, 0x00050041u, 0x0000014fu, 0x00000150u, 0x00000137u, 0x000000c0u, 0x0006003du, 0x0000003au,
	0x00000151u, 0x00000150u, 0x00000002u, 0x00000010u, 0x0003003eu, 0x0000014du, 0x00000151u, 0x00050041u,
	0x0000014fu, 0x00000154u, 0x00000137u, 0x000000c3u, 0x0006003du, 0x0000003au, 0x00000155u, 0x00000154u,
	0x00000002u, 0x00000010u, 0x0003003eu, 0x00000152u, 0x00000155u, 0x00050041u, 0x0000014fu, 0x00000158u,
	0x00000137u, 0x000000c6u, 0x0006003du, 0x0000003au, 0x00000159u, 0x00000158u, 0x00000002u, 0x00000010u,
	0x0003003eu, 0x00000156u, 0x00000159u, 0x000300f7u, 0x0000015eu, 0x00000000u, 0x000400fau, 0x00000108u,
	0x0000015du, 0x0000015fu, 0x000200f8u, 0x0000015fu, 0x00050041u, 0x00000053u, 0x00000160u, 0x00000156u,
	0x0000010cu, 0x0004003du, 0x00000009u, 0x00000161u, 0x00000160u, 0x000200f9u, 0x0000015eu, 0x000200f8u,
	0x0000015du, 0x000200f9u, 0x0000015eu, 0x000200f8u, 0x0000015eu, 0x000700f5u, 0x00000009u, 0x000008ceu,
	0x0000002bu, 0x0000015du, 0x00000161u, 0x0000015fu, 0x000400a8u, 0x00000014u, 0x00000164u, 0x00000108u,
	0x000300f7u, 0x00000166u, 0x00000000u, 0x000400fau, 0x00000164u, 0x00000165u, 0x00000166u, 0x000200f8u,
	0x00000165u, 0x00060041u, 0x00000142u, 0x00000169u, 0x00000126u, 0x0000009bu, 0x000000ccu, 0x0005003eu,
	0x00000169u, 0x000008ceu, 0x00000002u, 0x00000004u, 0x000500aeu, 0x00000014u, 0x0000016du, 0x000009bcu,
	0x0000016cu, 0x000300f7u, 0x0000016fu, 0x00000000u, 0x000400fau, 0x0000016du, 0x0000016eu, 0x0000016fu,
	0x000200f8u, 0x0000016eu, 0x000200f9u, 0x00000171u, 0x000200f8u, 0x00000171u, 0x000700f5u, 0x00000009u,
	0x000008cfu, 0x0000002bu, 0x0000016eu, 0x00000182u, 0x00000172u, 0x000500b0u, 0x00000014u, 0x00000177u,
	0x000008cfu, 0x000000feu, 0x000400f6u, 0x00000173u, 0x00000172u, 0x00000000u, 0x000400fau, 0x00000177u,
	0x00000172u, 0x00000173u, 0x000200f8u, 0x00000172u, 0x00050080u, 0x00000009u, 0x0000017au, 0x000000f7u,
	0x000008cfu, 0x00060041u, 0x00000142u, 0x0000017bu, 0x00000126u, 0x0000009bu, 0x0000017au, 0x0005003eu,
	0x0000017bu, 0x00000147u, 0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x0000017fu, 0x0000017du,
	0x000008cfu, 0x00060041u, 0x00000142u, 0x00000180u, 0x00000126u, 0x0000009bu, 0x0000017fu, 0x0005003eu,
	0x00000180u, 0x0000002bu, 0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x00000182u, 0x000008cfu,
	0x00000090u, 0x000200f9u, 0x00000171u, 0x000200f8u, 0x00000173u, 0x000200f9u, 0x0000016fu, 0x000200f8u,
	0x0000016fu, 0x000200f9u, 0x00000166u, 0x000200f8u, 0x00000166u, 0x000500acu, 0x00000014u, 0x00000186u,
	0x000009ceu, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x00000187u, 0x00000186u, 0x0000002cu, 0x0000002bu,
	0x000500b2u, 0x00000014u, 0x0000018bu, 0x000009ceu, 0x0000018au, 0x000600a9u, 0x00000009u, 0x0000018cu,
	0x0000018bu, 0x0000002cu, 0x0000002bu, 0x000500c7u, 0x00000009u, 0x0000018du, 0x00000187u, 0x0000018cu,
	0x00050086u, 0x00000009u, 0x00000193u, 0x000009c2u, 0x00000192u, 0x000500b2u, 0x00000014u, 0x00000194u,
	0x000009ceu, 0x00000193u, 0x000600a9u, 0x00000009u, 0x00000195u, 0x00000194u, 0x0000002cu, 0x0000002bu,
	0x000500c7u, 0x00000009u, 0x00000196u, 0x0000018du, 0x00000195u, 0x000500b2u, 0x00000014u, 0x0000019bu,
	0x000009ceu, 0x000009b9u, 0x000600a9u, 0x00000009u, 0x0000019cu, 0x0000019bu, 0x0000002cu, 0x0000002bu,
	0x000500c7u, 0x00000009u, 0x0000019du, 0x00000196u, 0x0000019cu, 0x000300f7u, 0x000001a2u, 0x00000000u,
	0x000400fau, 0x00000114u, 0x000001a1u, 0x000001a2u, 0x000200f8u, 0x000001a1u, 0x000500abu, 0x00000014u,
	0x000001a5u, 0x000009c5u, 0x0000002bu, 0x000200f9u, 0x000001a2u, 0x000200f8u, 0x000001a2u, 0x000700f5u,
	0x00000014u, 0x000001a6u, 0x00000114u, 0x00000166u, 0x000001a5u, 0x000001a1u, 0x000600a9u, 0x00000009u,
	0x000009edu, 0x000001a6u, 0x0000010cu, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x000001afu, 0x00000108u,
	0x000001adu, 0x000001aeu, 0x000500aau, 0x00000014u, 0x000001b1u, 0x0000019du, 0x0000002bu, 0x000400a8u,
	0x00000014u, 0x000001b2u, 0x000001b1u, 0x000300f7u, 0x000001b4u, 0x00000000u, 0x000400fau, 0x000001b2u,
	0x000001b3u, 0x000001b4u, 0x000200f8u, 0x000001b3u, 0x000500acu, 0x00000014u, 0x000001b8u, 0x000009c5u,
	0x000001afu, 0x000200f9u, 0x000001b4u, 0x000200f8u, 0x000001b4u, 0x000700f5u, 0x00000014u, 0x000001b9u,
	0x000001b1u, 0x000001a2u, 0x000001b8u, 0x000001b3u, 0x000300f7u, 0x000001bbu, 0x00000000u, 0x000400fau,
	0x000001b9u, 0x000001bau, 0x000001bbu, 0x000200f8u, 0x000001bau, 0x00040053u, 0x00000009u, 0x000009f0u,
	0x000001c5u, 0x00040053u, 0x00000009u, 0x000009f1u, 0x00000112u, 0x000600a9u, 0x00000009u, 0x000001bdu,
	0x000001a6u, 0x000001c5u, 0x00000112u, 0x000200f9u, 0x000001bbu, 0x000200f8u, 0x000001bbu, 0x000700f5u,
	0x00000009u, 0x000008d5u, 0x000009edu, 0x000001b4u, 0x000001bdu, 0x000001bau, 0x000300f7u, 0x000001c2u,
	0x00000000u, 0x000400fau, 0x00000108u, 0x000001c1u, 0x000001c3u, 0x000200f8u, 0x000001c3u, 0x000600a9u,
	0x00000009u, 0x000001c6u, 0x0000010eu, 0x000001c5u, 0x0000002cu, 0x000200f9u, 0x000001c2u, 0x000200f8u,
	0x000001c1u, 0x000200f9u, 0x000001c2u, 0x000200f8u, 0x000001c2u, 0x000700f5u, 0x00000009u, 0x000008d3u,
	0x0000010cu, 0x000001c1u, 0x000001c6u, 0x000001c3u, 0x000500b0u, 0x00000014u, 0x000001cbu, 0x000009a9u,
	0x000000feu, 0x000300f7u, 0x000001cdu, 0x00000000u, 0x000400fau, 0x000001cbu, 0x000001ccu, 0x000001d0u,
	0x000200f8u, 0x000001d0u, 0x0004007cu, 0x000001d1u, 0x000001d8u, 0x00000992u, 0x00060041u, 0x00000142u,
	0x000001dbu, 0x000001d8u, 0x0000009bu, 0x0000009bu, 0x0006003du, 0x00000009u, 0x000001dcu, 0x000001dbu,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000001dfu, 0x000001d8u, 0x0000009bu, 0x00000090u,
	0x0006003du, 0x00000009u, 0x000001e0u, 0x000001dfu, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x000001e3u, 0x000001d8u, 0x0000009bu, 0x000000aeu, 0x0006003du, 0x00000009u, 0x000001e4u, 0x000001e3u,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000001e7u, 0x000001d8u, 0x0000009bu, 0x000000b1u,
	0x0006003du, 0x00000009u, 0x000001e8u, 0x000001e7u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x000001ebu, 0x000001d8u, 0x0000009bu, 0x000000b4u, 0x0006003du, 0x00000009u, 0x000001ecu, 0x000001ebu,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000001efu, 0x000001d8u, 0x0000009bu, 0x000000b7u,
	0x0006003du, 0x00000009u, 0x000001f0u, 0x000001efu, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x000001f3u, 0x000001d8u, 0x0000009bu, 0x000000bau, 0x0006003du, 0x00000009u, 0x000001f4u, 0x000001f3u,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000001f7u, 0x000001d8u, 0x0000009bu, 0x000000bdu,
	0x0006003du, 0x00000009u, 0x000001f8u, 0x000001f7u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x000001fbu, 0x00000126u, 0x0000009bu, 0x0000009bu, 0x0005003eu, 0x000001fbu, 0x000001dcu, 0x00000002u,
	0x00000004u, 0x00060041u, 0x00000142u, 0x000001feu, 0x00000126u, 0x0000009bu, 0x00000090u, 0x0005003eu,
	0x000001feu, 0x000001e0u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x00000201u, 0x00000126u,
	0x0000009bu, 0x000000aeu, 0x0005003eu, 0x00000201u, 0x000001e4u, 0x00000002u, 0x00000004u, 0x00060041u,
	0x00000142u, 0x00000204u, 0x00000126u, 0x0000009bu, 0x000000b1u, 0x0005003eu, 0x00000204u, 0x000001e8u,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x00000207u, 0x00000126u, 0x0000009bu, 0x000000b4u,
	0x0005003eu, 0x00000207u, 0x000001ecu, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x0000020au,
	0x00000126u, 0x0000009bu, 0x000000b7u, 0x0005003eu, 0x0000020au, 0x000001f0u, 0x00000002u, 0x00000004u,
	0x00060041u, 0x00000142u, 0x0000020du, 0x00000126u, 0x0000009bu, 0x000000bau, 0x0005003eu, 0x0000020du,
	0x000001f4u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x00000210u, 0x00000126u, 0x0000009bu,
	0x000000bdu, 0x0005003eu, 0x00000210u, 0x000001f8u, 0x00000002u, 0x00000004u, 0x000500abu, 0x00000014u,
	0x00000213u, 0x000001e8u, 0x0000002bu, 0x000300f7u, 0x00000215u, 0x00000000u, 0x000400fau, 0x00000213u,
	0x00000214u, 0x00000215u, 0x000200f8u, 0x00000214u, 0x000500c5u, 0x00000009u, 0x00000217u, 0x000008d5u,
	0x0000002cu, 0x000200f9u, 0x00000215u, 0x000200f8u, 0x00000215u, 0x000700f5u, 0x00000009u, 0x000008d6u,
	0x000008d5u, 0x000001d0u, 0x00000217u, 0x00000214u, 0x000500acu, 0x00000014u, 0x0000021bu, 0x000001dcu,
	0x000009c5u, 0x000600a9u, 0x00000009u, 0x0000021cu, 0x0000021bu, 0x0000002cu, 0x0000002bu, 0x000500abu,
	0x00000014u, 0x00000220u, 0x000001ecu, 0x000009c5u, 0x000600a9u, 0x00000009u, 0x00000221u, 0x00000220u,
	0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000222u, 0x0000021cu, 0x00000221u, 0x000500abu,
	0x00000014u, 0x00000223u, 0x00000222u, 0x0000002bu, 0x000300f7u, 0x00000225u, 0x00000000u, 0x000400fau,
	0x00000223u, 0x00000224u, 0x00000225u, 0x000200f8u, 0x00000224u, 0x000500c5u, 0x00000009u, 0x00000227u,
	0x000008d6u, 0x0000010cu, 0x000200f9u, 0x00000225u, 0x000200f8u, 0x00000225u, 0x000700f5u, 0x00000009u,
	0x000008d7u, 0x000008d6u, 0x00000215u, 0x00000227u, 0x00000224u, 0x000500c5u, 0x00000009u, 0x0000022au,
	0x000001e0u, 0x000001e4u, 0x000500c6u, 0x00000009u, 0x0000022du, 0x000001f0u, 0x000008d3u, 0x000500c5u,
	0x00000009u, 0x0000022eu, 0x0000022au, 0x0000022du, 0x000500c6u, 0x00000009u, 0x00000232u, 0x000001f4u,
	0x000009c8u, 0x000500c5u, 0x00000009u, 0x00000233u, 0x0000022eu, 0x00000232u, 0x000500c6u, 0x00000009u,
	0x00000237u, 0x000001f8u, 0x000009cbu, 0x000500c5u, 0x00000009u, 0x00000238u, 0x00000233u, 0x00000237u,
	0x000500abu, 0x00000014u, 0x00000239u, 0x00000238u, 0x0000002bu, 0x000300f7u, 0x0000023bu, 0x00000000u,
	0x000400fau, 0x00000239u, 0x0000023au, 0x0000023bu, 0x000200f8u, 0x0000023au, 0x000500c5u, 0x00000009u,
	0x0000023du, 0x000008d7u, 0x00000112u, 0x000200f9u, 0x0000023bu, 0x000200f8u, 0x0000023bu, 0x000700f5u,
	0x00000009u, 0x000008ddu, 0x000008d7u, 0x00000225u, 0x0000023du, 0x0000023au, 0x000200f9u, 0x000001cdu,
	0x000200f8u, 0x000001ccu, 0x000500c5u, 0x00000009u, 0x000001cfu, 0x000008d5u, 0x00000112u, 0x000200f9u,
	0x000001cdu, 0x000200f8u, 0x000001cdu, 0x000700f5u, 0x00000009u, 0x000008dcu, 0x000001cfu, 0x000001ccu,
	0x000008ddu, 0x0000023bu, 0x000700f5u, 0x00000009u, 0x000008d8u, 0x0000002bu, 0x000001ccu, 0x000001dcu,
	0x0000023bu, 0x00050041u, 0x00000053u, 0x0000023eu, 0x0000014du, 0x0000002bu, 0x0004003du, 0x00000009u,
	0x0000023fu, 0x0000023eu, 0x000500aeu, 0x00000014u, 0x00000242u, 0x0000023fu, 0x000009acu, 0x000300f7u,
	0x00000244u, 0x00000000u, 0x000400fau, 0x00000242u, 0x00000243u, 0x00000247u, 0x000200f8u, 0x00000247u,
	0x0004007cu, 0x000001d1u, 0x0000024au, 0x00000994u, 0x0004003du, 0x00000009u, 0x0000024cu, 0x0000023eu,
	0x00060041u, 0x00000142u, 0x0000024du, 0x0000024au, 0x0000009bu, 0x0000024cu, 0x0006003du, 0x00000009u,
	0x0000024eu, 0x0000024du, 0x00000002u, 0x00000004u, 0x000500abu, 0x00000014u, 0x00000250u, 0x0000024eu,
	0x000008d8u, 0x000300f7u, 0x00000252u, 0x00000000u, 0x000400fau, 0x00000250u, 0x00000251u, 0x00000252u,
	0x000200f8u, 0x00000251u, 0x000500c5u, 0x00000009u, 0x00000254u, 0x000008dcu, 0x0000010cu, 0x000200f9u,
	0x00000252u, 0x000200f8u, 0x00000252u, 0x000700f5u, 0x00000009u, 0x000008dfu, 0x000008dcu, 0x00000247u,
	0x00000254u, 0x00000251u, 0x000200f9u, 0x00000244u, 0x000200f8u, 0x00000243u, 0x000500c5u, 0x00000009u,
	0x00000246u, 0x000008dcu, 0x0000002cu, 0x000200f9u, 0x00000244u, 0x000200f8u, 0x00000244u, 0x000700f5u,
	0x00000009u, 0x000008deu, 0x00000246u, 0x00000243u, 0x000008dfu, 0x00000252u, 0x00050041u, 0x00000053u,
	0x00000255u, 0x00000152u, 0x0000002bu, 0x0004003du, 0x00000009u, 0x00000256u, 0x00000255u, 0x000500aeu,
	0x00000014u, 0x00000259u, 0x00000256u, 0x000009afu, 0x000300f7u, 0x0000025bu, 0x00000000u, 0x000400fau,
	0x00000259u, 0x0000025au, 0x0000025eu, 0x000200f8u, 0x0000025eu, 0x0004007cu, 0x000001d1u, 0x00000261u,
	0x00000996u, 0x0004003du, 0x00000009u, 0x00000263u, 0x00000255u, 0x00060041u, 0x00000142u, 0x00000264u,
	0x00000261u, 0x0000009bu, 0x00000263u, 0x0006003du, 0x00000009u, 0x00000265u, 0x00000264u, 0x00000002u,
	0x00000004u, 0x000500abu, 0x00000014u, 0x00000266u, 0x00000265u, 0x0000002bu, 0x000300f7u, 0x00000268u,
	0x00000000u, 0x000400fau, 0x00000266u, 0x00000267u, 0x00000268u, 0x000200f8u, 0x00000267u, 0x000500c5u,
	0x00000009u, 0x0000026au, 0x000008deu, 0x0000002cu, 0x000200f9u, 0x00000268u, 0x000200f8u, 0x00000268u,
	0x000700f5u, 0x00000009u, 0x000008e1u, 0x000008deu, 0x0000025eu, 0x0000026au, 0x00000267u, 0x000200f9u,
	0x0000025bu, 0x000200f8u, 0x0000025au, 0x000500c5u, 0x00000009u, 0x0000025du, 0x000008deu, 0x0000002cu,
	0x000200f9u, 0x0000025bu, 0x000200f8u, 0x0000025bu, 0x000700f5u, 0x00000009u, 0x000008e0u, 0x0000025du,
	0x0000025au, 0x000008e1u, 0x00000268u, 0x00050041u, 0x00000053u, 0x0000026bu, 0x00000152u, 0x0000002cu,
	0x0004003du, 0x00000009u, 0x0000026cu, 0x0000026bu, 0x000500aeu, 0x00000014u, 0x0000026fu, 0x0000026cu,
	0x000009b2u, 0x000300f7u, 0x00000271u, 0x00000000u, 0x000400fau, 0x0000026fu, 0x00000270u, 0x00000274u,
	0x000200f8u, 0x00000274u, 0x0004007cu, 0x000001d1u, 0x00000277u, 0x00000998u, 0x0004003du, 0x00000009u,
	0x00000279u, 0x0000026bu, 0x00060041u, 0x00000142u, 0x0000027au, 0x00000277u, 0x0000009bu, 0x00000279u,
	0x0006003du, 0x00000009u, 0x0000027bu, 0x0000027au, 0x00000002u, 0x00000004u, 0x000500abu, 0x00000014u,
	0x0000027cu, 0x0000027bu, 0x0000002bu, 0x000300f7u, 0x0000027eu, 0x00000000u, 0x000400fau, 0x0000027cu,
	0x0000027du, 0x0000027eu, 0x000200f8u, 0x0000027du, 0x000500c5u, 0x00000009u, 0x00000280u, 0x000008e0u,
	0x0000002cu, 0x000200f9u, 0x0000027eu, 0x000200f8u, 0x0000027eu, 0x000700f5u, 0x00000009u, 0x000008e3u,
	0x000008e0u, 0x00000274u, 0x00000280u, 0x0000027du, 0x000200f9u, 0x00000271u, 0x000200f8u, 0x00000270u,
	0x000500c5u, 0x00000009u, 0x00000273u, 0x000008e0u, 0x0000002cu, 0x000200f9u, 0x00000271u, 0x000200f8u,
	0x00000271u, 0x000700f5u, 0x00000009u, 0x000008e2u, 0x00000273u, 0x00000270u, 0x000008e3u, 0x0000027eu,
	0x00050041u, 0x00000053u, 0x00000281u, 0x00000152u, 0x0000010cu, 0x0004003du, 0x00000009u, 0x00000282u,
	0x00000281u, 0x000500aeu, 0x00000014u, 0x00000285u, 0x00000282u, 0x000009b5u, 0x000300f7u, 0x00000287u,
	0x00000000u, 0x000400fau, 0x00000285u, 0x00000286u, 0x0000028au, 0x000200f8u, 0x0000028au, 0x0004007cu,
	0x000001d1u, 0x0000028du, 0x0000099au, 0x0004003du, 0x00000009u, 0x0000028fu, 0x00000281u, 0x00060041u,
	0x00000142u, 0x00000290u, 0x0000028du, 0x0000009bu, 0x0000028fu, 0x0006003du, 0x00000009u, 0x00000291u,
	0x00000290u, 0x00000002u, 0x00000004u, 0x000500abu, 0x00000014u, 0x00000292u, 0x00000291u, 0x0000002bu,
	0x000300f7u, 0x00000294u, 0x00000000u, 0x000400fau, 0x00000292u, 0x00000293u, 0x00000294u, 0x000200f8u,
	0x00000293u, 0x000500c5u, 0x00000009u, 0x00000296u, 0x000008e2u, 0x0000002cu, 0x000200f9u, 0x00000294u,
	0x000200f8u, 0x00000294u, 0x000700f5u, 0x00000009u, 0x000008e5u, 0x000008e2u, 0x0000028au, 0x00000296u,
	0x00000293u, 0x000200f9u, 0x00000287u, 0x000200f8u, 0x00000286u, 0x000500c5u, 0x00000009u, 0x00000289u,
	0x000008e2u, 0x0000002cu, 0x000200f9u, 0x00000287u, 0x000200f8u, 0x00000287u, 0x000700f5u, 0x00000009u,
	0x000008e4u, 0x00000289u, 0x00000286u, 0x000008e5u, 0x00000294u, 0x00050041u, 0x00000053u, 0x00000297u,
	0x00000152u, 0x00000074u, 0x0004003du, 0x00000009u, 0x00000298u, 0x00000297u, 0x000500aeu, 0x00000014u,
	0x0000029bu, 0x00000298u, 0x000009b7u, 0x000300f7u, 0x0000029du, 0x00000000u, 0x000400fau, 0x0000029bu,
	0x0000029cu, 0x000002a0u, 0x000200f8u, 0x000002a0u, 0x0004007cu, 0x000001d1u, 0x000002a3u, 0x0000099cu,
	0x0004003du, 0x00000009u, 0x000002a5u, 0x00000297u, 0x00060041u, 0x00000142u, 0x000002a6u, 0x000002a3u,
	0x0000009bu, 0x000002a5u, 0x0006003du, 0x00000009u, 0x000002a7u, 0x000002a6u, 0x00000002u, 0x00000004u,
	0x000500abu, 0x00000014u, 0x000002a8u, 0x000002a7u, 0x0000002bu, 0x000300f7u, 0x000002aau, 0x00000000u,
	0x000400fau, 0x000002a8u, 0x000002a9u, 0x000002aau, 0x000200f8u, 0x000002a9u, 0x000500c5u, 0x00000009u,
	0x000002acu, 0x000008e4u, 0x0000002cu, 0x000200f9u, 0x000002aau, 0x000200f8u, 0x000002aau, 0x000700f5u,
	0x00000009u, 0x000008f4u, 0x000008e4u, 0x000002a0u, 0x000002acu, 0x000002a9u, 0x000200f9u, 0x0000029du,
	0x000200f8u, 0x0000029cu, 0x000500c5u, 0x00000009u, 0x0000029fu, 0x000008e4u, 0x0000002cu, 0x000200f9u,
	0x0000029du, 0x000200f8u, 0x0000029du, 0x000700f5u, 0x00000009u, 0x000008f3u, 0x0000029fu, 0x0000029cu,
	0x000008f4u, 0x000002aau, 0x000300f7u, 0x000002b1u, 0x00000000u, 0x000400fau, 0x00000108u, 0x000002b0u,
	0x000002b5u, 0x000200f8u, 0x000002b5u, 0x00050041u, 0x00000053u, 0x000002b6u, 0x00000156u, 0x0000002bu,
	0x0004003du, 0x00000009u, 0x000002b7u, 0x000002b6u, 0x000500abu, 0x00000014u, 0x000002b8u, 0x000002b7u,
	0x0000002bu, 0x000200f9u, 0x000002b1u, 0x000200f8u, 0x000002b0u, 0x00050041u, 0x00000053u, 0x000002b2u,
	0x00000156u, 0x0000002bu, 0x0004003du, 0x00000009u, 0x000002b3u, 0x000002b2u, 0x000500aau, 0x00000014u,
	0x000002b4u, 0x000002b3u, 0x0000002cu, 0x000200f9u, 0x000002b1u, 0x000200f8u, 0x000002b1u, 0x000700f5u,
	0x00000014u, 0x000008e6u, 0x000002b4u, 0x000002b0u, 0x000002b8u, 0x000002b5u, 0x000300f7u, 0x000002bcu,
	0x00000000u, 0x000400fau, 0x00000108u, 0x000002bbu, 0x000002c3u, 0x000200f8u, 0x000002c3u, 0x000300f7u,
	0x000002c8u, 0x00000000u, 0x000400fau, 0x0000011eu, 0x000002c7u, 0x000002ccu, 0x000200f8u, 0x000002ccu,
	0x00050041u, 0x00000053u, 0x000002cdu, 0x00000156u, 0x0000002cu, 0x0004003du, 0x00000009u, 0x000002ceu,
	0x000002cdu, 0x000500abu, 0x00000014u, 0x000002cfu, 0x000002ceu, 0x0000002bu, 0x000200f9u, 0x000002c8u,
	0x000200f8u, 0x000002c7u, 0x00050041u, 0x00000053u, 0x000002c9u, 0x00000156u, 0x0000002cu, 0x0004003du,
	0x00000009u, 0x000002cau, 0x000002c9u, 0x000500abu, 0x00000014u, 0x000002cbu, 0x000002cau, 0x0000002cu,
	0x000200f9u, 0x000002c8u, 0x000200f8u, 0x000002c8u, 0x000700f5u, 0x00000014u, 0x000008e7u, 0x000002cbu,
	0x000002c7u, 0x000002cfu, 0x000002ccu, 0x000600a9u, 0x00000009u, 0x000002d1u, 0x000008e7u, 0x0000002cu,
	0x0000002bu, 0x000500abu, 0x00000014u, 0x000002d4u, 0x000008ceu, 0x0000002bu, 0x000600a9u, 0x00000009u,
	0x000002d5u, 0x000002d4u, 0x0000002cu, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x000002d7u, 0x0000010eu,
	0x0000002cu, 0x0000002bu, 0x000500b0u, 0x00000014u, 0x000002d9u, 0x000008ceu, 0x0000010cu, 0x000600a9u,
	0x00000009u, 0x000002dau, 0x000002d9u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000002dbu,
	0x000002d7u, 0x000002dau, 0x000500acu, 0x00000014u, 0x000002ddu, 0x000008ceu, 0x000000feu, 0x000600a9u,
	0x00000009u, 0x000002deu, 0x000002ddu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000002dfu,
	0x000002dbu, 0x000002deu, 0x000500b0u, 0x00000014u, 0x000002e3u, 0x000009ceu, 0x000008ceu, 0x000600a9u,
	0x00000009u, 0x000002e4u, 0x000002e3u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000002e5u,
	0x000002dfu, 0x000002e4u, 0x000500b0u, 0x00000014u, 0x000002e8u, 0x000009bcu, 0x0000016cu, 0x000600a9u,
	0x00000009u, 0x000002e9u, 0x000002e8u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000002eau,
	0x000002e5u, 0x000002e9u, 0x000500c7u, 0x00000009u, 0x000002ebu, 0x000002d5u, 0x000002eau, 0x00050041u,
	0x00000053u, 0x000002edu, 0x00000156u, 0x0000002cu, 0x0004003du, 0x00000009u, 0x000002eeu, 0x000002edu,
	0x000500acu, 0x00000014u, 0x000002efu, 0x000002eeu, 0x0000002cu, 0x000600a9u, 0x00000009u, 0x000002f0u,
	0x000002efu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000002f1u, 0x000002d1u, 0x000002f0u,
	0x000500c5u, 0x00000009u, 0x000002f3u, 0x000002f1u, 0x000002ebu, 0x000200f9u, 0x000002bcu, 0x000200f8u,
	0x000002bbu, 0x00050041u, 0x00000053u, 0x000002beu, 0x00000156u, 0x0000002cu, 0x0004003du, 0x00000009u,
	0x000002bfu, 0x000002beu, 0x00050041u, 0x00000053u, 0x000002c0u, 0x00000156u, 0x0000010cu, 0x0004003du,
	0x00000009u, 0x000002c1u, 0x000002c0u, 0x000500c5u, 0x00000009u, 0x000002c2u, 0x000002bfu, 0x000002c1u,
	0x000200f9u, 0x000002bcu, 0x000200f8u, 0x000002bcu, 0x000700f5u, 0x00000009u, 0x000008e8u, 0x000002c2u,
	0x000002bbu, 0x000002f3u, 0x000002c8u, 0x000600a9u, 0x00000009u, 0x000002f6u, 0x00000119u, 0x0000002cu,
	0x0000002bu, 0x00050041u, 0x00000053u, 0x000002f7u, 0x00000156u, 0x0000002bu, 0x0004003du, 0x00000009u,
	0x000002f8u, 0x000002f7u, 0x000500abu, 0x00000014u, 0x000002f9u, 0x000002f8u, 0x0000002bu, 0x000600a9u,
	0x00000009u, 0x000002fau, 0x000002f9u, 0x0000002cu, 0x0000002bu, 0x000500c7u, 0x00000009u, 0x000002fbu,
	0x000002f6u, 0x000002fau, 0x00050041u, 0x00000053u, 0x000002fcu, 0x0000014du, 0x0000002cu, 0x0004003du,
	0x00000009u, 0x000002fdu, 0x000002fcu, 0x000500c5u, 0x00000009u, 0x000002feu, 0x000002fbu, 0x000002fdu,
	0x00050041u, 0x00000053u, 0x000002ffu, 0x0000014du, 0x0000010cu, 0x0004003du, 0x00000009u, 0x00000300u,
	0x000002ffu, 0x000500c5u, 0x00000009u, 0x00000301u, 0x000002feu, 0x00000300u, 0x00050041u, 0x00000053u,
	0x00000302u, 0x0000014du, 0x00000074u, 0x0004003du, 0x00000009u, 0x00000303u, 0x00000302u, 0x000500b0u,
	0x00000014u, 0x00000304u, 0x00000303u, 0x0000002cu, 0x000600a9u, 0x00000009u, 0x00000305u, 0x00000304u,
	0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000306u, 0x00000301u, 0x00000305u, 0x0004003du,
	0x00000009u, 0x00000308u, 0x00000302u, 0x000500acu, 0x00000014u, 0x00000309u, 0x00000308u, 0x0000010cu,
	0x000600a9u, 0x00000009u, 0x0000030au, 0x00000309u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u,
	0x0000030bu, 0x00000306u, 0x0000030au, 0x0004003du, 0x00000009u, 0x0000030du, 0x000002f7u, 0x000500acu,
	0x00000014u, 0x0000030eu, 0x0000030du, 0x0000002cu, 0x000600a9u, 0x00000009u, 0x0000030fu, 0x0000030eu,
	0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000310u, 0x0000030bu, 0x0000030fu, 0x000500c5u,
	0x00000009u, 0x00000312u, 0x00000310u, 0x000008e8u, 0x00050041u, 0x00000053u, 0x00000313u, 0x00000156u,
	0x00000074u, 0x0004003du, 0x00000009u, 0x00000314u, 0x00000313u, 0x000500c7u, 0x00000009u, 0x00000316u,
	0x00000314u, 0x00000315u, 0x000500c5u, 0x00000009u, 0x00000317u, 0x00000312u, 0x00000316u, 0x00050041u,
	0x0000031cu, 0x0000031du, 0x00000137u, 0x0000009bu, 0x0006003du, 0x0000000eu, 0x0000031eu, 0x0000031du,
	0x00000002u, 0x00000010u, 0x0003003eu, 0x0000031bu, 0x0000031eu, 0x00050041u, 0x0000031cu, 0x00000320u,
	0x00000137u, 0x00000090u, 0x0006003du, 0x0000000eu, 0x00000321u, 0x00000320u, 0x00000002u, 0x00000010u,
	0x0003003eu, 0x0000031fu, 0x00000321u, 0x0008004fu, 0x00000007u, 0x0000059eu, 0x0000031eu, 0x0000031eu,
	0x00000000u, 0x00000001u, 0x00000002u, 0x0008004fu, 0x00000007u, 0x000005a0u, 0x00000321u, 0x00000321u,
	0x00000000u, 0x00000001u, 0x00000002u, 0x000500b8u, 0x00000027u, 0x000005a1u, 0x0000059eu, 0x000005a0u,
	0x0004009bu, 0x00000014u, 0x000005a2u, 0x000005a1u, 0x000400a8u, 0x00000014u, 0x000005a3u, 0x000005a2u,
	0x000600a9u, 0x00000009u, 0x000005a4u, 0x000005a3u, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu,
	0x000005c7u, 0x0000059eu, 0x000500c7u, 0x0000001cu, 0x000005c8u, 0x000005c7u, 0x00000022u, 0x000500b0u,
	0x00000027u, 0x000005cau, 0x000005c8u, 0x00000026u, 0x0004009bu, 0x00000014u, 0x000005cbu, 0x000005cau,
	0x000400a8u, 0x00000014u, 0x000005ccu, 0x000005cbu, 0x000600a9u, 0x00000009u, 0x000005cdu, 0x000005ccu,
	0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x000005cfu, 0x000005c8u, 0x0000002fu, 0x000500aeu,
	0x00000027u, 0x000005d0u, 0x000005cfu, 0x00000032u, 0x0004009bu, 0x00000014u, 0x000005d1u, 0x000005d0u,
	0x000400a8u, 0x00000014u, 0x000005d2u, 0x000005d1u, 0x000600a9u, 0x00000009u, 0x000005d3u, 0x000005d2u,
	0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000005d4u, 0x000005cdu, 0x000005d3u, 0x0004007cu,
	0x0000001cu, 0x000005d9u, 0x000005a0u, 0x000500c7u, 0x0000001cu, 0x000005dau, 0x000005d9u, 0x00000022u,
	0x000500b0u, 0x00000027u, 0x000005dcu, 0x000005dau, 0x00000026u, 0x0004009bu, 0x00000014u, 0x000005ddu,
	0x000005dcu, 0x000400a8u, 0x00000014u, 0x000005deu, 0x000005ddu, 0x000600a9u, 0x00000009u, 0x000005dfu,
	0x000005deu, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x000005e1u, 0x000005dau, 0x0000002fu,
	0x000500aeu, 0x00000027u, 0x000005e2u, 0x000005e1u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x000005e3u,
	0x000005e2u, 0x000400a8u, 0x00000014u, 0x000005e4u, 0x000005e3u, 0x000600a9u, 0x00000009u, 0x000005e5u,
	0x000005e4u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000005e6u, 0x000005dfu, 0x000005e5u,
	0x000500c5u, 0x00000009u, 0x000005b6u, 0x000005d4u, 0x000005e6u, 0x00050041u, 0x00000075u, 0x000005b7u,
	0x0000031bu, 0x00000074u, 0x0004003du, 0x00000006u, 0x000005b8u, 0x000005b7u, 0x0004007cu, 0x00000009u,
	0x000005b9u, 0x000005b8u, 0x00050041u, 0x00000075u, 0x000005bau, 0x0000031fu, 0x00000074u, 0x0004003du,
	0x00000006u, 0x000005bbu, 0x000005bau, 0x0004007cu, 0x00000009u, 0x000005bcu, 0x000005bbu, 0x000500c5u,
	0x00000009u, 0x000005bdu, 0x000005b9u, 0x000005bcu, 0x000500abu, 0x00000014u, 0x000005beu, 0x000005bdu,
	0x0000002bu, 0x000600a9u, 0x00000009u, 0x000005bfu, 0x000005beu, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x000005c0u, 0x000005b6u, 0x000005bfu, 0x000500c5u, 0x00000009u, 0x000005c2u, 0x000005c0u,
	0x000005a4u, 0x000500c5u, 0x00000009u, 0x00000324u, 0x00000317u, 0x000005c2u, 0x000300f7u, 0x00000328u,
	0x00000000u, 0x000400fau, 0x000008e6u, 0x00000327u, 0x00000333u, 0x000200f8u, 0x00000333u, 0x000200f9u,
	0x00000328u, 0x000200f8u, 0x00000327u, 0x00050041u, 0x0000031cu, 0x0000032cu, 0x00000137u, 0x000000aeu,
	0x0006003du, 0x0000000eu, 0x0000032du, 0x0000032cu, 0x00000002u, 0x00000010u, 0x0003003eu, 0x0000032bu,
	0x0000032du, 0x00050041u, 0x0000031cu, 0x0000032fu, 0x00000137u, 0x000000b1u, 0x0006003du, 0x0000000eu,
	0x00000330u, 0x0000032fu, 0x00000002u, 0x00000010u, 0x0003003eu, 0x0000032eu, 0x00000330u, 0x0008004fu,
	0x00000007u, 0x000005f0u, 0x0000032du, 0x0000032du, 0x00000000u, 0x00000001u, 0x00000002u, 0x0008004fu,
	0x00000007u, 0x000005f2u, 0x00000330u, 0x00000330u, 0x00000000u, 0x00000001u, 0x00000002u, 0x000500b8u,
	0x00000027u, 0x000005f3u, 0x000005f0u, 0x000005f2u, 0x0004009bu, 0x00000014u, 0x000005f4u, 0x000005f3u,
	0x000400a8u, 0x00000014u, 0x000005f5u, 0x000005f4u, 0x000600a9u, 0x00000009u, 0x000005f6u, 0x000005f5u,
	0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x00000619u, 0x000005f0u, 0x000500c7u, 0x0000001cu,
	0x0000061au, 0x00000619u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x0000061cu, 0x0000061au, 0x00000026u,
	0x0004009bu, 0x00000014u, 0x0000061du, 0x0000061cu, 0x000400a8u, 0x00000014u, 0x0000061eu, 0x0000061du,
	0x000600a9u, 0x00000009u, 0x0000061fu, 0x0000061eu, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu,
	0x00000621u, 0x0000061au, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x00000622u, 0x00000621u, 0x00000032u,
	0x0004009bu, 0x00000014u, 0x00000623u, 0x00000622u, 0x000400a8u, 0x00000014u, 0x00000624u, 0x00000623u,
	0x000600a9u, 0x00000009u, 0x00000625u, 0x00000624u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u,
	0x00000626u, 0x0000061fu, 0x00000625u, 0x0004007cu, 0x0000001cu, 0x0000062bu, 0x000005f2u, 0x000500c7u,
	0x0000001cu, 0x0000062cu, 0x0000062bu, 0x00000022u, 0x000500b0u, 0x00000027u, 0x0000062eu, 0x0000062cu,
	0x00000026u, 0x0004009bu, 0x00000014u, 0x0000062fu, 0x0000062eu, 0x000400a8u, 0x00000014u, 0x00000630u,
	0x0000062fu, 0x000600a9u, 0x00000009u, 0x00000631u, 0x00000630u, 0x0000002cu, 0x0000002bu, 0x00050082u,
	0x0000001cu, 0x00000633u, 0x0000062cu, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x00000634u, 0x00000633u,
	0x00000032u, 0x0004009bu, 0x00000014u, 0x00000635u, 0x00000634u, 0x000400a8u, 0x00000014u, 0x00000636u,
	0x00000635u, 0x000600a9u, 0x00000009u, 0x00000637u, 0x00000636u, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x00000638u, 0x00000631u, 0x00000637u, 0x000500c5u, 0x00000009u, 0x00000608u, 0x00000626u,
	0x00000638u, 0x00050041u, 0x00000075u, 0x00000609u, 0x0000032bu, 0x00000074u, 0x0004003du, 0x00000006u,
	0x0000060au, 0x00000609u, 0x0004007cu, 0x00000009u, 0x0000060bu, 0x0000060au, 0x00050041u, 0x00000075u,
	0x0000060cu, 0x0000032eu, 0x00000074u, 0x0004003du, 0x00000006u, 0x0000060du, 0x0000060cu, 0x0004007cu,
	0x00000009u, 0x0000060eu, 0x0000060du, 0x000500c5u, 0x00000009u, 0x0000060fu, 0x0000060bu, 0x0000060eu,
	0x000500abu, 0x00000014u, 0x00000610u, 0x0000060fu, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x00000611u,
	0x00000610u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000612u, 0x00000608u, 0x00000611u,
	0x000500c5u, 0x00000009u, 0x00000614u, 0x00000612u, 0x000005f6u, 0x000200f9u, 0x00000328u, 0x000200f8u,
	0x00000328u, 0x000700f5u, 0x00000009u, 0x000008ebu, 0x00000614u, 0x00000327u, 0x0000002bu, 0x00000333u,
	0x000500c5u, 0x00000009u, 0x00000335u, 0x00000324u, 0x000008ebu, 0x00050041u, 0x0000031cu, 0x00000339u,
	0x00000137u, 0x000000b4u, 0x0006003du, 0x0000000eu, 0x0000033au, 0x00000339u, 0x00000002u, 0x00000010u,
	0x0003003eu, 0x00000338u, 0x0000033au, 0x00050041u, 0x0000031cu, 0x0000033cu, 0x00000137u, 0x000000b7u,
	0x0006003du, 0x0000000eu, 0x0000033du, 0x0000033cu, 0x00000002u, 0x00000010u, 0x0003003eu, 0x0000033bu,
	0x0000033du, 0x0008004fu, 0x00000007u, 0x00000642u, 0x0000033au, 0x0000033au, 0x00000000u, 0x00000001u,
	0x00000002u, 0x0008004fu, 0x00000007u, 0x00000644u, 0x0000033du, 0x0000033du, 0x00000000u, 0x00000001u,
	0x00000002u, 0x000500b8u, 0x00000027u, 0x00000645u, 0x00000642u, 0x00000644u, 0x0004009bu, 0x00000014u,
	0x00000646u, 0x00000645u, 0x000400a8u, 0x00000014u, 0x00000647u, 0x00000646u, 0x000600a9u, 0x00000009u,
	0x00000648u, 0x00000647u, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x0000066bu, 0x00000642u,
	0x000500c7u, 0x0000001cu, 0x0000066cu, 0x0000066bu, 0x00000022u, 0x000500b0u, 0x00000027u, 0x0000066eu,
	0x0000066cu, 0x00000026u, 0x0004009bu, 0x00000014u, 0x0000066fu, 0x0000066eu, 0x000400a8u, 0x00000014u,
	0x00000670u, 0x0000066fu, 0x000600a9u, 0x00000009u, 0x00000671u, 0x00000670u, 0x0000002cu, 0x0000002bu,
	0x00050082u, 0x0000001cu, 0x00000673u, 0x0000066cu, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x00000674u,
	0x00000673u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x00000675u, 0x00000674u, 0x000400a8u, 0x00000014u,
	0x00000676u, 0x00000675u, 0x000600a9u, 0x00000009u, 0x00000677u, 0x00000676u, 0x0000002cu, 0x0000002bu,
	0x000500c5u, 0x00000009u, 0x00000678u, 0x00000671u, 0x00000677u, 0x0004007cu, 0x0000001cu, 0x0000067du,
	0x00000644u, 0x000500c7u, 0x0000001cu, 0x0000067eu, 0x0000067du, 0x00000022u, 0x000500b0u, 0x00000027u,
	0x00000680u, 0x0000067eu, 0x00000026u, 0x0004009bu, 0x00000014u, 0x00000681u, 0x00000680u, 0x000400a8u,
	0x00000014u, 0x00000682u, 0x00000681u, 0x000600a9u, 0x00000009u, 0x00000683u, 0x00000682u, 0x0000002cu,
	0x0000002bu, 0x00050082u, 0x0000001cu, 0x00000685u, 0x0000067eu, 0x0000002fu, 0x000500aeu, 0x00000027u,
	0x00000686u, 0x00000685u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x00000687u, 0x00000686u, 0x000400a8u,
	0x00000014u, 0x00000688u, 0x00000687u, 0x000600a9u, 0x00000009u, 0x00000689u, 0x00000688u, 0x0000002cu,
	0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000068au, 0x00000683u, 0x00000689u, 0x000500c5u, 0x00000009u,
	0x0000065au, 0x00000678u, 0x0000068au, 0x00050041u, 0x00000075u, 0x0000065bu, 0x00000338u, 0x00000074u,
	0x0004003du, 0x00000006u, 0x0000065cu, 0x0000065bu, 0x0004007cu, 0x00000009u, 0x0000065du, 0x0000065cu,
	0x00050041u, 0x00000075u, 0x0000065eu, 0x0000033bu, 0x00000074u, 0x0004003du, 0x00000006u, 0x0000065fu,
	0x0000065eu, 0x0004007cu, 0x00000009u, 0x00000660u, 0x0000065fu, 0x000500c5u, 0x00000009u, 0x00000661u,
	0x0000065du, 0x00000660u, 0x000500abu, 0x00000014u, 0x00000662u, 0x00000661u, 0x0000002bu, 0x000600a9u,
	0x00000009u, 0x00000663u, 0x00000662u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000664u,
	0x0000065au, 0x00000663u, 0x000500c5u, 0x00000009u, 0x00000666u, 0x00000664u, 0x00000648u, 0x000500c5u,
	0x00000009u, 0x00000340u, 0x00000335u, 0x00000666u, 0x000500abu, 0x00000014u, 0x00000342u, 0x00000340u,
	0x0000002bu, 0x000300f7u, 0x00000344u, 0x00000000u, 0x000400fau, 0x00000342u, 0x00000343u, 0x00000344u,
	0x000200f8u, 0x00000343u, 0x000500c5u, 0x00000009u, 0x00000346u, 0x000008f3u, 0x00000112u, 0x000200f9u,
	0x00000344u, 0x000200f8u, 0x00000344u, 0x000700f5u, 0x00000009u, 0x000008f9u, 0x000008f3u, 0x00000328u,
	0x00000346u, 0x00000343u, 0x000200f9u, 0x00000349u, 0x000200f8u, 0x00000349u, 0x000700f5u, 0x00000009u,
	0x000008f7u, 0x0000002bu, 0x00000344u, 0x0000097eu, 0x0000034cu, 0x000700f5u, 0x00000009u, 0x000008f6u,
	0x0000002bu, 0x00000344u, 0x00000364u, 0x0000034cu, 0x000500b0u, 0x00000014u, 0x0000034fu, 0x000008f6u,
	0x00000074u, 0x000400f6u, 0x0000034bu, 0x0000034cu, 0x00000000u, 0x000400fau, 0x0000034fu, 0x0000034au,
	0x0000034bu, 0x000200f8u, 0x0000034au, 0x00060041u, 0x0000031cu, 0x00000353u, 0x00000137u, 0x000000bau,
	0x000008f6u, 0x0006003du, 0x0000000eu, 0x00000354u, 0x00000353u, 0x00000002u, 0x00000010u, 0x0004007cu,
	0x0000003au, 0x0000068fu, 0x00000354u, 0x000500c7u, 0x0000003au, 0x00000690u, 0x0000068fu, 0x0000003fu,
	0x000500b0u, 0x00000043u, 0x00000692u, 0x00000690u, 0x00000042u, 0x0004009bu, 0x00000014u, 0x00000693u,
	0x00000692u, 0x000400a8u, 0x00000014u, 0x00000694u, 0x00000693u, 0x000600a9u, 0x00000009u, 0x00000695u,
	0x00000694u, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000003au, 0x00000697u, 0x00000690u, 0x00000049u,
	0x000500aeu, 0x00000043u, 0x00000698u, 0x00000697u, 0x0000004bu, 0x0004009bu, 0x00000014u, 0x00000699u,
	0x00000698u, 0x000400a8u, 0x00000014u, 0x0000069au, 0x00000699u, 0x000600a9u, 0x00000009u, 0x0000069bu,
	0x0000069au, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000069cu, 0x00000695u, 0x0000069bu,
	0x000500c5u, 0x00000009u, 0x00000357u, 0x000008f7u, 0x0000069cu, 0x000300f7u, 0x0000035au, 0x00000000u,
	0x000400fau, 0x000008e6u, 0x00000359u, 0x0000035au, 0x000200f8u, 0x00000359u, 0x00060041u, 0x0000031cu,
	0x0000035eu, 0x00000137u, 0x000000bdu, 0x000008f6u, 0x0006003du, 0x0000000eu, 0x0000035fu, 0x0000035eu,
	0x00000002u, 0x00000010u, 0x0004007cu, 0x0000003au, 0x000006a1u, 0x0000035fu, 0x000500c7u, 0x0000003au,
	0x000006a2u, 0x000006a1u, 0x0000003fu, 0x000500b0u, 0x00000043u, 0x000006a4u, 0x000006a2u, 0x00000042u,
	0x0004009bu, 0x00000014u, 0x000006a5u, 0x000006a4u, 0x000400a8u, 0x00000014u, 0x000006a6u, 0x000006a5u,
	0x000600a9u, 0x00000009u, 0x000006a7u, 0x000006a6u, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000003au,
	0x000006a9u, 0x000006a2u, 0x00000049u, 0x000500aeu, 0x00000043u, 0x000006aau, 0x000006a9u, 0x0000004bu,
	0x0004009bu, 0x00000014u, 0x000006abu, 0x000006aau, 0x000400a8u, 0x00000014u, 0x000006acu, 0x000006abu,
	0x000600a9u, 0x00000009u, 0x000006adu, 0x000006acu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u,
	0x000006aeu, 0x000006a7u, 0x000006adu, 0x000500c5u, 0x00000009u, 0x00000362u, 0x00000357u, 0x000006aeu,
	0x000200f9u, 0x0000035au, 0x000200f8u, 0x0000035au, 0x000700f5u, 0x00000009u, 0x0000097eu, 0x00000357u,
	0x0000034au, 0x00000362u, 0x00000359u, 0x000200f9u, 0x0000034cu, 0x000200f8u, 0x0000034cu, 0x00050080u,
	0x00000009u, 0x00000364u, 0x000008f6u, 0x00000090u, 0x000200f9u, 0x00000349u, 0x000200f8u, 0x0000034bu,
	0x000500abu, 0x00000014u, 0x00000366u, 0x000008f7u, 0x0000002bu, 0x000300f7u, 0x00000368u, 0x00000000u,
	0x000400fau, 0x00000366u, 0x00000367u, 0x00000368u, 0x000200f8u, 0x00000367u, 0x000500c5u, 0x00000009u,
	0x0000036au, 0x000008f9u, 0x000000f7u, 0x000200f9u, 0x00000368u, 0x000200f8u, 0x00000368u, 0x000700f5u,
	0x00000009u, 0x000008feu, 0x000008f9u, 0x0000034bu, 0x0000036au, 0x00000367u, 0x0007000cu, 0x00000009u,
	0x0000036eu, 0x00000001u, 0x00000026u, 0x000009ceu, 0x0000018au, 0x0007000cu, 0x00000009u, 0x00000371u,
	0x00000001u, 0x00000026u, 0x0000036eu, 0x000009b9u, 0x000300f7u, 0x00000374u, 0x00000000u, 0x000400fau,
	0x00000108u, 0x00000373u, 0x000003cau, 0x000200f8u, 0x000003cau, 0x0004007cu, 0x000003cbu, 0x000003d4u,
	0x0000099eu, 0x000200f9u, 0x000003d7u, 0x000200f8u, 0x000003d7u, 0x000700f5u, 0x00000009u, 0x000008fdu,
	0x000008feu, 0x000003cau, 0x00000982u, 0x000003dau, 0x000700f5u, 0x00000009u, 0x000008fbu, 0x0000002bu,
	0x000003cau, 0x00000980u, 0x000003dau, 0x000700f5u, 0x00000009u, 0x000008fau, 0x0000002bu, 0x000003cau,
	0x0000045du, 0x000003dau, 0x000500b0u, 0x00000014u, 0x000003deu, 0x000008fau, 0x00000371u, 0x000400f6u,
	0x000003d9u, 0x000003dau, 0x00000000u, 0x000400fau, 0x000003deu, 0x000003d8u, 0x000003d9u, 0x000200f8u,
	0x000003d8u, 0x00060041u, 0x000003e4u, 0x000003e5u, 0x000003d4u, 0x00000090u, 0x000008fau, 0x00050041u,
	0x0000031cu, 0x000009d1u, 0x000003e5u, 0x0000002bu, 0x0006003du, 0x0000000eu, 0x000009d2u, 0x000009d1u,
	0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009d3u, 0x000003e5u, 0x0000002cu, 0x0006003du,
	0x0000000eu, 0x000009d4u, 0x000009d3u, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009d5u,
	0x000003e5u, 0x0000010cu, 0x0006003du, 0x0000000eu, 0x000009d6u, 0x000009d5u, 0x00000002u, 0x00000010u,
	0x00050041u, 0x0000031cu, 0x000009d7u, 0x000003e5u, 0x00000074u, 0x0006003du, 0x0000000eu, 0x000009d8u,
	0x000009d7u, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009d9u, 0x000003e5u, 0x00000112u,
	0x0006003du, 0x0000000eu, 0x000009dau, 0x000009d9u, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu,
	0x000009dbu, 0x000003e5u, 0x00000192u, 0x0006003du, 0x0000000eu, 0x000009dcu, 0x000009dbu, 0x00000002u,
	0x00000010u, 0x00050041u, 0x0000031cu, 0x000009ddu, 0x000003e5u, 0x000001c5u, 0x0006003du, 0x0000000eu,
	0x000009deu, 0x000009ddu, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009dfu, 0x000003e5u,
	0x0000099fu, 0x0006003du, 0x0000000eu, 0x000009e0u, 0x000009dfu, 0x00000002u, 0x00000010u, 0x00050041u,
	0x0000014fu, 0x000009e1u, 0x000003e5u, 0x000000feu, 0x0006003du, 0x0000003au, 0x000009e2u, 0x000009e1u,
	0x00000002u, 0x00000010u, 0x0003003eu, 0x000008c6u, 0x000009e2u, 0x000500abu, 0x00000014u, 0x000003fbu,
	0x000008ceu, 0x0000002bu, 0x000300f7u, 0x000003feu, 0x00000000u, 0x000400fau, 0x000003fbu, 0x000003fdu,
	0x00000404u, 0x000200f8u, 0x00000404u, 0x00050041u, 0x00000053u, 0x000008c8u, 0x000008c6u, 0x0000010cu,
	0x0004003du, 0x00000009u, 0x00000406u, 0x000008c8u, 0x000500abu, 0x00000014u, 0x00000407u, 0x00000406u,
	0x0000002bu, 0x000600a9u, 0x00000009u, 0x00000408u, 0x00000407u, 0x0000002cu, 0x0000002bu, 0x000200f9u,
	0x000003feu, 0x000200f8u, 0x000003fdu, 0x00050041u, 0x00000053u, 0x000008c7u, 0x000008c6u, 0x0000010cu,
	0x0004003du, 0x00000009u, 0x00000400u, 0x000008c7u, 0x000500aeu, 0x00000014u, 0x00000402u, 0x00000400u,
	0x000008ceu, 0x000600a9u, 0x00000009u, 0x00000403u, 0x00000402u, 0x0000002cu, 0x0000002bu, 0x000200f9u,
	0x000003feu, 0x000200f8u, 0x000003feu, 0x000700f5u, 0x00000009u, 0x000008ffu, 0x00000403u, 0x000003fdu,
	0x00000408u, 0x00000404u, 0x0003003eu, 0x0000040bu, 0x000009d2u, 0x0003003eu, 0x0000040eu, 0x000009d4u,
	0x0008004fu, 0x00000007u, 0x00000765u, 0x000009d2u, 0x000009d2u, 0x00000000u, 0x00000001u, 0x00000002u,
	0x0008004fu, 0x00000007u, 0x00000767u, 0x000009d4u, 0x000009d4u, 0x00000000u, 0x00000001u, 0x00000002u,
	0x000500bcu, 0x00000027u, 0x00000768u, 0x00000765u, 0x00000767u, 0x0004009bu, 0x00000014u, 0x00000769u,
	0x00000768u, 0x000400a8u, 0x00000014u, 0x0000076au, 0x00000769u, 0x000600a9u, 0x00000009u, 0x0000076bu,
	0x0000076au, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x00000785u, 0x00000765u, 0x000500c7u,
	0x0000001cu, 0x00000786u, 0x00000785u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x00000788u, 0x00000786u,
	0x00000026u, 0x0004009bu, 0x00000014u, 0x00000789u, 0x00000788u, 0x000400a8u, 0x00000014u, 0x0000078au,
	0x00000789u, 0x000600a9u, 0x00000009u, 0x0000078bu, 0x0000078au, 0x0000002cu, 0x0000002bu, 0x00050082u,
	0x0000001cu, 0x0000078du, 0x00000786u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x0000078eu, 0x0000078du,
	0x00000032u, 0x0004009bu, 0x00000014u, 0x0000078fu, 0x0000078eu, 0x000400a8u, 0x00000014u, 0x00000790u,
	0x0000078fu, 0x000600a9u, 0x00000009u, 0x00000791u, 0x00000790u, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x00000792u, 0x0000078bu, 0x00000791u, 0x0004007cu, 0x0000001cu, 0x00000797u, 0x00000767u,
	0x000500c7u, 0x0000001cu, 0x00000798u, 0x00000797u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x0000079au,
	0x00000798u, 0x00000026u, 0x0004009bu, 0x00000014u, 0x0000079bu, 0x0000079au, 0x000400a8u, 0x00000014u,
	0x0000079cu, 0x0000079bu, 0x000600a9u, 0x00000009u, 0x0000079du, 0x0000079cu, 0x0000002cu, 0x0000002bu,
	0x00050082u, 0x0000001cu, 0x0000079fu, 0x00000798u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x000007a0u,
	0x0000079fu, 0x00000032u, 0x0004009bu, 0x00000014u, 0x000007a1u, 0x000007a0u, 0x000400a8u, 0x00000014u,
	0x000007a2u, 0x000007a1u, 0x000600a9u, 0x00000009u, 0x000007a3u, 0x000007a2u, 0x0000002cu, 0x0000002bu,
	0x000500c5u, 0x00000009u, 0x000007a4u, 0x0000079du, 0x000007a3u, 0x000500c5u, 0x00000009u, 0x00000774u,
	0x00000792u, 0x000007a4u, 0x00050041u, 0x00000075u, 0x00000775u, 0x0000040bu, 0x00000074u, 0x0004003du,
	0x00000006u, 0x00000776u, 0x00000775u, 0x0004007cu, 0x00000009u, 0x00000777u, 0x00000776u, 0x00050041u,
	0x00000075u, 0x00000778u, 0x0000040eu, 0x00000074u, 0x0004003du, 0x00000006u, 0x00000779u, 0x00000778u,
	0x0004007cu, 0x00000009u, 0x0000077au, 0x00000779u, 0x000500c5u, 0x00000009u, 0x0000077bu, 0x00000777u,
	0x0000077au, 0x000500abu, 0x00000014u, 0x0000077cu, 0x0000077bu, 0x0000002bu, 0x000600a9u, 0x00000009u,
	0x0000077du, 0x0000077cu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000077eu, 0x00000774u,
	0x0000077du, 0x000500c5u, 0x00000009u, 0x00000780u, 0x0000077eu, 0x0000076bu, 0x000300f7u, 0x00000416u,
	0x00000000u, 0x000400fau, 0x000008e6u, 0x00000415u, 0x0000041fu, 0x000200f8u, 0x0000041fu, 0x000200f9u,
	0x00000416u, 0x000200f8u, 0x00000415u, 0x0003003eu, 0x00000417u, 0x000009dau, 0x0003003eu, 0x0000041au,
	0x000009dcu, 0x0008004fu, 0x00000007u, 0x000007b7u, 0x000009dau, 0x000009dau, 0x00000000u, 0x00000001u,
	0x00000002u, 0x0008004fu, 0x00000007u, 0x000007b9u, 0x000009dcu, 0x000009dcu, 0x00000000u, 0x00000001u,
	0x00000002u, 0x000500bcu, 0x00000027u, 0x000007bau, 0x000007b7u, 0x000007b9u, 0x0004009bu, 0x00000014u,
	0x000007bbu, 0x000007bau, 0x000400a8u, 0x00000014u, 0x000007bcu, 0x000007bbu, 0x000600a9u, 0x00000009u,
	0x000007bdu, 0x000007bcu, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x000007d7u, 0x000007b7u,
	0x000500c7u, 0x0000001cu, 0x000007d8u, 0x000007d7u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x000007dau,
	0x000007d8u, 0x00000026u, 0x0004009bu, 0x00000014u, 0x000007dbu, 0x000007dau, 0x000400a8u, 0x00000014u,
	0x000007dcu, 0x000007dbu, 0x000600a9u, 0x00000009u, 0x000007ddu, 0x000007dcu, 0x0000002cu, 0x0000002bu,
	0x00050082u, 0x0000001cu, 0x000007dfu, 0x000007d8u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x000007e0u,
	0x000007dfu, 0x00000032u, 0x0004009bu, 0x00000014u, 0x000007e1u, 0x000007e0u, 0x000400a8u, 0x00000014u,
	0x000007e2u, 0x000007e1u, 0x000600a9u, 0x00000009u, 0x000007e3u, 0x000007e2u, 0x0000002cu, 0x0000002bu,
	0x000500c5u, 0x00000009u, 0x000007e4u, 0x000007ddu, 0x000007e3u, 0x0004007cu, 0x0000001cu, 0x000007e9u,
	0x000007b9u, 0x000500c7u, 0x0000001cu, 0x000007eau, 0x000007e9u, 0x00000022u, 0x000500b0u, 0x00000027u,
	0x000007ecu, 0x000007eau, 0x00000026u, 0x0004009bu, 0x00000014u, 0x000007edu, 0x000007ecu, 0x000400a8u,
	0x00000014u, 0x000007eeu, 0x000007edu, 0x000600a9u, 0x00000009u, 0x000007efu, 0x000007eeu, 0x0000002cu,
	0x0000002bu, 0x00050082u, 0x0000001cu, 0x000007f1u, 0x000007eau, 0x0000002fu, 0x000500aeu, 0x00000027u,
	0x000007f2u, 0x000007f1u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x000007f3u, 0x000007f2u, 0x000400a8u,
	0x00000014u, 0x000007f4u, 0x000007f3u, 0x000600a9u, 0x00000009u, 0x000007f5u, 0x000007f4u, 0x0000002cu,
	0x0000002bu, 0x000500c5u, 0x00000009u, 0x000007f6u, 0x000007efu, 0x000007f5u, 0x000500c5u, 0x00000009u,
	0x000007c6u, 0x000007e4u, 0x000007f6u, 0x00050041u, 0x00000075u, 0x000007c7u, 0x00000417u, 0x00000074u,
	0x0004003du, 0x00000006u, 0x000007c8u, 0x000007c7u, 0x0004007cu, 0x00000009u, 0x000007c9u, 0x000007c8u,
	0x00050041u, 0x00000075u, 0x000007cau, 0x0000041au, 0x00000074u, 0x0004003du, 0x00000006u, 0x000007cbu,
	0x000007cau, 0x0004007cu, 0x00000009u, 0x000007ccu, 0x000007cbu, 0x000500c5u, 0x00000009u, 0x000007cdu,
	0x000007c9u, 0x000007ccu, 0x000500abu, 0x00000014u, 0x000007ceu, 0x000007cdu, 0x0000002bu, 0x000600a9u,
	0x00000009u, 0x000007cfu, 0x000007ceu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000007d0u,
	0x000007c6u, 0x000007cfu, 0x000500c5u, 0x00000009u, 0x000007d2u, 0x000007d0u, 0x000007bdu, 0x000200f9u,
	0x00000416u, 0x000200f8u, 0x00000416u, 0x000700f5u, 0x00000009u, 0x00000902u, 0x000007d2u, 0x00000415u,
	0x0000002bu, 0x0000041fu, 0x000500c5u, 0x00000009u, 0x00000421u, 0x00000780u, 0x00000902u, 0x0003003eu,
	0x00000422u, 0x000009d6u, 0x0003003eu, 0x00000425u, 0x000009d8u, 0x0008004fu, 0x00000007u, 0x00000809u,
	0x000009d6u, 0x000009d6u, 0x00000000u, 0x00000001u, 0x00000002u, 0x0008004fu, 0x00000007u, 0x0000080bu,
	0x000009d8u, 0x000009d8u, 0x00000000u, 0x00000001u, 0x00000002u, 0x000500bcu, 0x00000027u, 0x0000080cu,
	0x00000809u, 0x0000080bu, 0x0004009bu, 0x00000014u, 0x0000080du, 0x0000080cu, 0x000400a8u, 0x00000014u,
	0x0000080eu, 0x0000080du, 0x000600a9u, 0x00000009u, 0x0000080fu, 0x0000080eu, 0x0000002cu, 0x0000002bu,
	0x0004007cu, 0x0000001cu, 0x00000829u, 0x00000809u, 0x000500c7u, 0x0000001cu, 0x0000082au, 0x00000829u,
	0x00000022u, 0x000500b0u, 0x00000027u, 0x0000082cu, 0x0000082au, 0x00000026u, 0x0004009bu, 0x00000014u,
	0x0000082du, 0x0000082cu, 0x000400a8u, 0x00000014u, 0x0000082eu, 0x0000082du, 0x000600a9u, 0x00000009u,
	0x0000082fu, 0x0000082eu, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x00000831u, 0x0000082au,
	0x0000002fu, 0x000500aeu, 0x00000027u, 0x00000832u, 0x00000831u, 0x00000032u, 0x0004009bu, 0x00000014u,
	0x00000833u, 0x00000832u, 0x000400a8u, 0x00000014u, 0x00000834u, 0x00000833u, 0x000600a9u, 0x00000009u,
	0x00000835u, 0x00000834u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000836u, 0x0000082fu,
	0x00000835u, 0x0004007cu, 0x0000001cu, 0x0000083bu, 0x0000080bu, 0x000500c7u, 0x0000001cu, 0x0000083cu,
	0x0000083bu, 0x00000022u, 0x000500b0u, 0x00000027u, 0x0000083eu, 0x0000083cu, 0x00000026u, 0x0004009bu,
	0x00000014u, 0x0000083fu, 0x0000083eu, 0x000400a8u, 0x00000014u, 0x00000840u, 0x0000083fu, 0x000600a9u,
	0x00000009u, 0x00000841u, 0x00000840u, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x00000843u,
	0x0000083cu, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x00000844u, 0x00000843u, 0x00000032u, 0x0004009bu,
	0x00000014u, 0x00000845u, 0x00000844u, 0x000400a8u, 0x00000014u, 0x00000846u, 0x00000845u, 0x000600a9u,
	0x00000009u, 0x00000847u, 0x00000846u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000848u,
	0x00000841u, 0x00000847u, 0x000500c5u, 0x00000009u, 0x00000818u, 0x00000836u, 0x00000848u, 0x00050041u,
	0x00000075u, 0x00000819u, 0x00000422u, 0x00000074u, 0x0004003du, 0x00000006u, 0x0000081au, 0x00000819u,
	0x0004007cu, 0x00000009u, 0x0000081bu, 0x0000081au, 0x00050041u, 0x00000075u, 0x0000081cu, 0x00000425u,
	0x00000074u, 0x0004003du, 0x00000006u, 0x0000081du, 0x0000081cu, 0x0004007cu, 0x00000009u, 0x0000081eu,
	0x0000081du, 0x000500c5u, 0x00000009u, 0x0000081fu, 0x0000081bu, 0x0000081eu, 0x000500abu, 0x00000014u,
	0x00000820u, 0x0000081fu, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x00000821u, 0x00000820u, 0x0000002cu,
	0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000822u, 0x00000818u, 0x00000821u, 0x000500c5u, 0x00000009u,
	0x00000824u, 0x00000822u, 0x0000080fu, 0x000500c5u, 0x00000009u, 0x0000042au, 0x00000421u, 0x00000824u,
	0x000300f7u, 0x0000042eu, 0x00000000u, 0x000400fau, 0x000008e6u, 0x0000042du, 0x00000437u, 0x000200f8u,
	0x00000437u, 0x000200f9u, 0x0000042eu, 0x000200f8u, 0x0000042du, 0x0003003eu, 0x0000042fu, 0x000009deu,
	0x0003003eu, 0x00000432u, 0x000009e0u, 0x0008004fu, 0x00000007u, 0x0000085bu, 0x000009deu, 0x000009deu,
	0x00000000u, 0x00000001u, 0x00000002u, 0x0008004fu, 0x00000007u, 0x0000085du, 0x000009e0u, 0x000009e0u,
	0x00000000u, 0x00000001u, 0x00000002u, 0x000500bcu, 0x00000027u, 0x0000085eu, 0x0000085bu, 0x0000085du,
	0x0004009bu, 0x00000014u, 0x0000085fu, 0x0000085eu, 0x000400a8u, 0x00000014u, 0x00000860u, 0x0000085fu,
	0x000600a9u, 0x00000009u, 0x00000861u, 0x00000860u, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu,
	0x0000087bu, 0x0000085bu, 0x000500c7u, 0x0000001cu, 0x0000087cu, 0x0000087bu, 0x00000022u, 0x000500b0u,
	0x00000027u, 0x0000087eu, 0x0000087cu, 0x00000026u, 0x0004009bu, 0x00000014u, 0x0000087fu, 0x0000087eu,
	0x000400a8u, 0x00000014u, 0x00000880u, 0x0000087fu, 0x000600a9u, 0x00000009u, 0x00000881u, 0x00000880u,
	0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x00000883u, 0x0000087cu, 0x0000002fu, 0x000500aeu,
	0x00000027u, 0x00000884u, 0x00000883u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x00000885u, 0x00000884u,
	0x000400a8u, 0x00000014u, 0x00000886u, 0x00000885u, 0x000600a9u, 0x00000009u, 0x00000887u, 0x00000886u,
	0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x00000888u, 0x00000881u, 0x00000887u, 0x0004007cu,
	0x0000001cu, 0x0000088du, 0x0000085du, 0x000500c7u, 0x0000001cu, 0x0000088eu, 0x0000088du, 0x00000022u,
	0x000500b0u, 0x00000027u, 0x00000890u, 0x0000088eu, 0x00000026u, 0x0004009bu, 0x00000014u, 0x00000891u,
	0x00000890u, 0x000400a8u, 0x00000014u, 0x00000892u, 0x00000891u, 0x000600a9u, 0x00000009u, 0x00000893u,
	0x00000892u, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu, 0x00000895u, 0x0000088eu, 0x0000002fu,
	0x000500aeu, 0x00000027u, 0x00000896u, 0x00000895u, 0x00000032u, 0x0004009bu, 0x00000014u, 0x00000897u,
	0x00000896u, 0x000400a8u, 0x00000014u, 0x00000898u, 0x00000897u, 0x000600a9u, 0x00000009u, 0x00000899u,
	0x00000898u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000089au, 0x00000893u, 0x00000899u,
	0x000500c5u, 0x00000009u, 0x0000086au, 0x00000888u, 0x0000089au, 0x00050041u, 0x00000075u, 0x0000086bu,
	0x0000042fu, 0x00000074u, 0x0004003du, 0x00000006u, 0x0000086cu, 0x0000086bu, 0x0004007cu, 0x00000009u,
	0x0000086du, 0x0000086cu, 0x00050041u, 0x00000075u, 0x0000086eu, 0x00000432u, 0x00000074u, 0x0004003du,
	0x00000006u, 0x0000086fu, 0x0000086eu, 0x0004007cu, 0x00000009u, 0x00000870u, 0x0000086fu, 0x000500c5u,
	0x00000009u, 0x00000871u, 0x0000086du, 0x00000870u, 0x000500abu, 0x00000014u, 0x00000872u, 0x00000871u,
	0x0000002bu, 0x000600a9u, 0x00000009u, 0x00000873u, 0x00000872u, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x00000874u, 0x0000086au, 0x00000873u, 0x000500c5u, 0x00000009u, 0x00000876u, 0x00000874u,
	0x00000861u, 0x000200f9u, 0x0000042eu, 0x000200f8u, 0x0000042eu, 0x000700f5u, 0x00000009u, 0x00000905u,
	0x00000876u, 0x0000042du, 0x0000002bu, 0x00000437u, 0x000500c5u, 0x00000009u, 0x00000439u, 0x0000042au,
	0x00000905u, 0x00050041u, 0x00000053u, 0x000008c9u, 0x000008c6u, 0x0000002bu, 0x0004003du, 0x00000009u,
	0x0000043bu, 0x000008c9u, 0x000500acu, 0x00000014u, 0x0000043cu, 0x0000043bu, 0x0000002cu, 0x000600a9u,
	0x00000009u, 0x0000043du, 0x0000043cu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000043eu,
	0x00000439u, 0x0000043du, 0x00050041u, 0x00000053u, 0x000008cau, 0x000008c6u, 0x0000002cu, 0x0004003du,
	0x00000009u, 0x00000440u, 0x000008cau, 0x000500aau, 0x00000014u, 0x00000441u, 0x00000440u, 0x0000002bu,
	0x000600a9u, 0x00000009u, 0x00000442u, 0x00000441u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u,
	0x00000443u, 0x0000043eu, 0x00000442u, 0x000500c5u, 0x00000009u, 0x00000445u, 0x00000443u, 0x000008ffu,
	0x00050041u, 0x00000053u, 0x000008cbu, 0x000008c6u, 0x00000074u, 0x0004003du, 0x00000009u, 0x00000447u,
	0x000008cbu, 0x000500c5u, 0x00000009u, 0x00000448u, 0x00000445u, 0x00000447u, 0x000500abu, 0x00000014u,
	0x0000044au, 0x00000448u, 0x0000002bu, 0x000300f7u, 0x0000044cu, 0x00000000u, 0x000400fau, 0x0000044au,
	0x0000044bu, 0x0000044fu, 0x000200f8u, 0x0000044fu, 0x000500b2u, 0x00000014u, 0x00000453u, 0x000008ceu,
	0x000000feu, 0x000500a7u, 0x00000014u, 0x00000454u, 0x000003fbu, 0x00000453u, 0x000300f7u, 0x00000456u,
	0x00000000u, 0x000400fau, 0x00000454u, 0x00000455u, 0x00000456u, 0x000200f8u, 0x00000455u, 0x00050041u,
	0x00000053u, 0x000008ccu, 0x000008c6u, 0x0000010cu, 0x0004003du, 0x00000009u, 0x00000458u, 0x000008ccu,
	0x000500c4u, 0x00000009u, 0x00000459u, 0x0000002cu, 0x00000458u, 0x000500c5u, 0x00000009u, 0x0000045bu,
	0x000008fbu, 0x00000459u, 0x000200f9u, 0x00000456u, 0x000200f8u, 0x00000456u, 0x000700f5u, 0x00000009u,
	0x00000981u, 0x000008fbu, 0x0000044fu, 0x0000045bu, 0x00000455u, 0x000200f9u, 0x0000044cu, 0x000200f8u,
	0x0000044bu, 0x000500c5u, 0x00000009u, 0x0000044eu, 0x000008fdu, 0x00000112u, 0x000200f9u, 0x0000044cu,
	0x000200f8u, 0x0000044cu, 0x000700f5u, 0x00000009u, 0x00000982u, 0x0000044eu, 0x0000044bu, 0x000008fdu,
	0x00000456u, 0x000700f5u, 0x00000009u, 0x00000980u, 0x000008fbu, 0x0000044bu, 0x00000981u, 0x00000456u,
	0x000200f9u, 0x000003dau, 0x000200f8u, 0x000003dau, 0x00050080u, 0x00000009u, 0x0000045du, 0x000008fau,
	0x00000090u, 0x000200f9u, 0x000003d7u, 0x000200f8u, 0x000003d9u, 0x000500aeu, 0x00000014u, 0x0000045fu,
	0x000008ceu, 0x0000010cu, 0x000500b2u, 0x00000014u, 0x00000461u, 0x000008ceu, 0x000000feu, 0x000500a7u,
	0x00000014u, 0x00000462u, 0x0000045fu, 0x00000461u, 0x000300f7u, 0x00000464u, 0x00000000u, 0x000400fau,
	0x00000462u, 0x00000463u, 0x00000464u, 0x000200f8u, 0x00000463u, 0x000500c4u, 0x00000009u, 0x00000467u,
	0x0000002cu, 0x000008ceu, 0x00050082u, 0x00000009u, 0x00000468u, 0x00000467u, 0x0000002cu, 0x000500abu,
	0x00000014u, 0x00000469u, 0x000008fbu, 0x00000468u, 0x000200f9u, 0x00000464u, 0x000200f8u, 0x00000464u,
	0x000700f5u, 0x00000014u, 0x0000046au, 0x00000462u, 0x000003d9u, 0x00000469u, 0x00000463u, 0x000300f7u,
	0x0000046cu, 0x00000000u, 0x000400fau, 0x0000046au, 0x0000046bu, 0x0000046cu, 0x000200f8u, 0x0000046bu,
	0x000500c5u, 0x00000009u, 0x0000046eu, 0x000008fdu, 0x00000112u, 0x000200f9u, 0x0000046cu, 0x000200f8u,
	0x0000046cu, 0x000700f5u, 0x00000009u, 0x00000920u, 0x000008fdu, 0x00000464u, 0x0000046eu, 0x0000046bu,
	0x000200f9u, 0x00000374u, 0x000200f8u, 0x00000373u, 0x0004007cu, 0x00000375u, 0x0000037fu, 0x0000099eu,
	0x000200f9u, 0x00000381u, 0x000200f8u, 0x00000381u, 0x000700f5u, 0x00000009u, 0x0000091fu, 0x000008feu,
	0x00000373u, 0x00000984u, 0x00000384u, 0x000700f5u, 0x00000009u, 0x0000091du, 0x0000002bu, 0x00000373u,
	0x000003c9u, 0x00000384u, 0x000500b0u, 0x00000014u, 0x00000388u, 0x0000091du, 0x00000371u, 0x000400f6u,
	0x00000383u, 0x00000384u, 0x00000000u, 0x000400fau, 0x00000388u, 0x00000382u, 0x00000383u, 0x000200f8u,
	0x00000382u, 0x00060041u, 0x0000038eu, 0x0000038fu, 0x0000037fu, 0x00000090u, 0x0000091du, 0x00050041u,
	0x0000031cu, 0x000009e3u, 0x0000038fu, 0x0000002bu, 0x0006003du, 0x0000000eu, 0x000009e4u, 0x000009e3u,
	0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009e5u, 0x0000038fu, 0x0000002cu, 0x0006003du,
	0x0000000eu, 0x000009e6u, 0x000009e5u, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000031cu, 0x000009e7u,
	0x0000038fu, 0x0000010cu, 0x0006003du, 0x0000000eu, 0x000009e8u, 0x000009e7u, 0x00000002u, 0x00000010u,
	0x00050041u, 0x0000031cu, 0x000009e9u, 0x0000038fu, 0x00000074u, 0x0006003du, 0x0000000eu, 0x000009eau,
	0x000009e9u, 0x00000002u, 0x00000010u, 0x00050041u, 0x0000014fu, 0x000009ebu, 0x0000038fu, 0x00000112u,
	0x0006003du, 0x0000003au, 0x000009ecu, 0x000009ebu, 0x00000002u, 0x00000010u, 0x0003003eu, 0x000008b9u,
	0x000009ecu, 0x0003003eu, 0x0000039du, 0x000009e4u, 0x0003003eu, 0x000003a0u, 0x000009e6u, 0x0008004fu,
	0x00000007u, 0x000006c1u, 0x000009e4u, 0x000009e4u, 0x00000000u, 0x00000001u, 0x00000002u, 0x0008004fu,
	0x00000007u, 0x000006c3u, 0x000009e6u, 0x000009e6u, 0x00000000u, 0x00000001u, 0x00000002u, 0x000500bcu,
	0x00000027u, 0x000006c4u, 0x000006c1u, 0x000006c3u, 0x0004009bu, 0x00000014u, 0x000006c5u, 0x000006c4u,
	0x000400a8u, 0x00000014u, 0x000006c6u, 0x000006c5u, 0x000600a9u, 0x00000009u, 0x000006c7u, 0x000006c6u,
	0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x000006e1u, 0x000006c1u, 0x000500c7u, 0x0000001cu,
	0x000006e2u, 0x000006e1u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x000006e4u, 0x000006e2u, 0x00000026u,
	0x0004009bu, 0x00000014u, 0x000006e5u, 0x000006e4u, 0x000400a8u, 0x00000014u, 0x000006e6u, 0x000006e5u,
	0x000600a9u, 0x00000009u, 0x000006e7u, 0x000006e6u, 0x0000002cu, 0x0000002bu, 0x00050082u, 0x0000001cu,
	0x000006e9u, 0x000006e2u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x000006eau, 0x000006e9u, 0x00000032u,
	0x0004009bu, 0x00000014u, 0x000006ebu, 0x000006eau, 0x000400a8u, 0x00000014u, 0x000006ecu, 0x000006ebu,
	0x000600a9u, 0x00000009u, 0x000006edu, 0x000006ecu, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u,
	0x000006eeu, 0x000006e7u, 0x000006edu, 0x0004007cu, 0x0000001cu, 0x000006f3u, 0x000006c3u, 0x000500c7u,
	0x0000001cu, 0x000006f4u, 0x000006f3u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x000006f6u, 0x000006f4u,
	0x00000026u, 0x0004009bu, 0x00000014u, 0x000006f7u, 0x000006f6u, 0x000400a8u, 0x00000014u, 0x000006f8u,
	0x000006f7u, 0x000600a9u, 0x00000009u, 0x000006f9u, 0x000006f8u, 0x0000002cu, 0x0000002bu, 0x00050082u,
	0x0000001cu, 0x000006fbu, 0x000006f4u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x000006fcu, 0x000006fbu,
	0x00000032u, 0x0004009bu, 0x00000014u, 0x000006fdu, 0x000006fcu, 0x000400a8u, 0x00000014u, 0x000006feu,
	0x000006fdu, 0x000600a9u, 0x00000009u, 0x000006ffu, 0x000006feu, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x00000700u, 0x000006f9u, 0x000006ffu, 0x000500c5u, 0x00000009u, 0x000006d0u, 0x000006eeu,
	0x00000700u, 0x00050041u, 0x00000075u, 0x000006d1u, 0x0000039du, 0x00000074u, 0x0004003du, 0x00000006u,
	0x000006d2u, 0x000006d1u, 0x0004007cu, 0x00000009u, 0x000006d3u, 0x000006d2u, 0x00050041u, 0x00000075u,
	0x000006d4u, 0x000003a0u, 0x00000074u, 0x0004003du, 0x00000006u, 0x000006d5u, 0x000006d4u, 0x0004007cu,
	0x00000009u, 0x000006d6u, 0x000006d5u, 0x000500c5u, 0x00000009u, 0x000006d7u, 0x000006d3u, 0x000006d6u,
	0x000500abu, 0x00000014u, 0x000006d8u, 0x000006d7u, 0x0000002bu, 0x000600a9u, 0x00000009u, 0x000006d9u,
	0x000006d8u, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x000006dau, 0x000006d0u, 0x000006d9u,
	0x000500c5u, 0x00000009u, 0x000006dcu, 0x000006dau, 0x000006c7u, 0x000300f7u, 0x000003a8u, 0x00000000u,
	0x000400fau, 0x000008e6u, 0x000003a7u, 0x000003b1u, 0x000200f8u, 0x000003b1u, 0x000200f9u, 0x000003a8u,
	0x000200f8u, 0x000003a7u, 0x0003003eu, 0x000003a9u, 0x000009e8u, 0x0003003eu, 0x000003acu, 0x000009eau,
	0x0008004fu, 0x00000007u, 0x00000713u, 0x000009e8u, 0x000009e8u, 0x00000000u, 0x00000001u, 0x00000002u,
	0x0008004fu, 0x00000007u, 0x00000715u, 0x000009eau, 0x000009eau, 0x00000000u, 0x00000001u, 0x00000002u,
	0x000500bcu, 0x00000027u, 0x00000716u, 0x00000713u, 0x00000715u, 0x0004009bu, 0x00000014u, 0x00000717u,
	0x00000716u, 0x000400a8u, 0x00000014u, 0x00000718u, 0x00000717u, 0x000600a9u, 0x00000009u, 0x00000719u,
	0x00000718u, 0x0000002cu, 0x0000002bu, 0x0004007cu, 0x0000001cu, 0x00000733u, 0x00000713u, 0x000500c7u,
	0x0000001cu, 0x00000734u, 0x00000733u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x00000736u, 0x00000734u,
	0x00000026u, 0x0004009bu, 0x00000014u, 0x00000737u, 0x00000736u, 0x000400a8u, 0x00000014u, 0x00000738u,
	0x00000737u, 0x000600a9u, 0x00000009u, 0x00000739u, 0x00000738u, 0x0000002cu, 0x0000002bu, 0x00050082u,
	0x0000001cu, 0x0000073bu, 0x00000734u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x0000073cu, 0x0000073bu,
	0x00000032u, 0x0004009bu, 0x00000014u, 0x0000073du, 0x0000073cu, 0x000400a8u, 0x00000014u, 0x0000073eu,
	0x0000073du, 0x000600a9u, 0x00000009u, 0x0000073fu, 0x0000073eu, 0x0000002cu, 0x0000002bu, 0x000500c5u,
	0x00000009u, 0x00000740u, 0x00000739u, 0x0000073fu, 0x0004007cu, 0x0000001cu, 0x00000745u, 0x00000715u,
	0x000500c7u, 0x0000001cu, 0x00000746u, 0x00000745u, 0x00000022u, 0x000500b0u, 0x00000027u, 0x00000748u,
	0x00000746u, 0x00000026u, 0x0004009bu, 0x00000014u, 0x00000749u, 0x00000748u, 0x000400a8u, 0x00000014u,
	0x0000074au, 0x00000749u, 0x000600a9u, 0x00000009u, 0x0000074bu, 0x0000074au, 0x0000002cu, 0x0000002bu,
	0x00050082u, 0x0000001cu, 0x0000074du, 0x00000746u, 0x0000002fu, 0x000500aeu, 0x00000027u, 0x0000074eu,
	0x0000074du, 0x00000032u, 0x0004009bu, 0x00000014u, 0x0000074fu, 0x0000074eu, 0x000400a8u, 0x00000014u,
	0x00000750u, 0x0000074fu, 0x000600a9u, 0x00000009u, 0x00000751u, 0x00000750u, 0x0000002cu, 0x0000002bu,
	0x000500c5u, 0x00000009u, 0x00000752u, 0x0000074bu, 0x00000751u, 0x000500c5u, 0x00000009u, 0x00000722u,
	0x00000740u, 0x00000752u, 0x00050041u, 0x00000075u, 0x00000723u, 0x000003a9u, 0x00000074u, 0x0004003du,
	0x00000006u, 0x00000724u, 0x00000723u, 0x0004007cu, 0x00000009u, 0x00000725u, 0x00000724u, 0x00050041u,
	0x00000075u, 0x00000726u, 0x000003acu, 0x00000074u, 0x0004003du, 0x00000006u, 0x00000727u, 0x00000726u,
	0x0004007cu, 0x00000009u, 0x00000728u, 0x00000727u, 0x000500c5u, 0x00000009u, 0x00000729u, 0x00000725u,
	0x00000728u, 0x000500abu, 0x00000014u, 0x0000072au, 0x00000729u, 0x0000002bu, 0x000600a9u, 0x00000009u,
	0x0000072bu, 0x0000072au, 0x0000002cu, 0x0000002bu, 0x000500c5u, 0x00000009u, 0x0000072cu, 0x00000722u,
	0x0000072bu, 0x000500c5u, 0x00000009u, 0x0000072eu, 0x0000072cu, 0x00000719u, 0x000200f9u, 0x000003a8u,
	0x000200f8u, 0x000003a8u, 0x000700f5u, 0x00000009u, 0x00000975u, 0x0000072eu, 0x000003a7u, 0x0000002bu,
	0x000003b1u, 0x000500c5u, 0x00000009u, 0x000003b3u, 0x000006dcu, 0x00000975u, 0x00050041u, 0x00000053u,
	0x000008bau, 0x000008b9u, 0x0000002bu, 0x0004003du, 0x00000009u, 0x000003b5u, 0x000008bau, 0x000500c6u,
	0x00000009u, 0x000003b6u, 0x000003b5u, 0x0000002cu, 0x000500c5u, 0x00000009u, 0x000003b7u, 0x000003b3u,
	0x000003b6u, 0x00050041u, 0x00000053u, 0x000008bbu, 0x000008b9u, 0x0000002cu, 0x0004003du, 0x00000009u,
	0x000003b9u, 0x000008bbu, 0x000500c6u, 0x00000009u, 0x000003bau, 0x000003b9u, 0x000001c5u, 0x000500c5u,
	0x00000009u, 0x000003bbu, 0x000003b7u, 0x000003bau, 0x00050041u, 0x00000053u, 0x000008bcu, 0x000008b9u,
	0x0000010cu, 0x0004003du, 0x00000009u, 0x000003bdu, 0x000008bcu, 0x000500c5u, 0x00000009u, 0x000003beu,
	0x000003bbu, 0x000003bdu, 0x00050041u, 0x00000053u, 0x000008bdu, 0x000008b9u, 0x00000074u, 0x0004003du,
	0x00000009u, 0x000003c0u, 0x000008bdu, 0x000500c5u, 0x00000009u, 0x000003c1u, 0x000003beu, 0x000003c0u,
	0x000500abu, 0x00000014u, 0x000003c3u, 0x000003c1u, 0x0000002bu, 0x000300f7u, 0x000003c5u, 0x00000000u,
	0x000400fau, 0x000003c3u, 0x000003c4u, 0x000003c5u, 0x000200f8u, 0x000003c4u, 0x000500c5u, 0x00000009u,
	0x000003c7u, 0x0000091fu, 0x00000112u, 0x000200f9u, 0x000003c5u, 0x000200f8u, 0x000003c5u, 0x000700f5u,
	0x00000009u, 0x00000984u, 0x0000091fu, 0x000003a8u, 0x000003c7u, 0x000003c4u, 0x000200f9u, 0x00000384u,
	0x000200f8u, 0x00000384u, 0x00050080u, 0x00000009u, 0x000003c9u, 0x0000091du, 0x00000090u, 0x000200f9u,
	0x00000381u, 0x000200f8u, 0x00000383u, 0x000200f9u, 0x00000374u, 0x000200f8u, 0x00000374u, 0x000700f5u,
	0x00000009u, 0x0000091eu, 0x0000091fu, 0x00000383u, 0x00000920u, 0x0000046cu, 0x00060041u, 0x00000142u,
	0x00000471u, 0x00000126u, 0x0000009bu, 0x000000c6u, 0x0005003eu, 0x00000471u, 0x0000091eu, 0x00000002u,
	0x00000004u, 0x000500abu, 0x00000014u, 0x00000476u, 0x0000091eu, 0x0000002bu, 0x000600a9u, 0x00000009u,
	0x00000477u, 0x00000476u, 0x0000002bu, 0x00000147u, 0x000300f7u, 0x0000047cu, 0x00000000u, 0x000400fau,
	0x000001b2u, 0x0000047bu, 0x0000047cu, 0x000200f8u, 0x0000047bu, 0x000500abu, 0x00000014u, 0x00000480u,
	0x000008ceu, 0x0000002bu, 0x000500a7u, 0x00000014u, 0x00000481u, 0x00000164u, 0x00000480u, 0x000300f7u,
	0x00000483u, 0x00000000u, 0x000400fau, 0x00000481u, 0x00000482u, 0x00000483u, 0x000200f8u, 0x00000482u,
	0x000500b0u, 0x00000014u, 0x00000486u, 0x000009bcu, 0x0000016cu, 0x000200f9u, 0x00000483u, 0x000200f8u,
	0x00000483u, 0x000700f5u, 0x00000014u, 0x00000487u, 0x00000481u, 0x0000047bu, 0x00000486u, 0x00000482u,
	0x000200f9u, 0x0000047cu, 0x000200f8u, 0x0000047cu, 0x000700f5u, 0x00000014u, 0x00000488u, 0x000001b1u,
	0x00000374u, 0x00000487u, 0x00000483u, 0x000300f7u, 0x0000048au, 0x00000000u, 0x000400fau, 0x00000488u,
	0x00000489u, 0x0000048au, 0x000200f8u, 0x00000489u, 0x000500c5u, 0x00000009u, 0x0000048cu, 0x0000091eu,
	0x00000112u, 0x000200f9u, 0x0000048au, 0x000200f8u, 0x0000048au, 0x000700f5u, 0x00000009u, 0x00000923u,
	0x0000091eu, 0x0000047cu, 0x0000048cu, 0x00000489u, 0x000600a9u, 0x00000009u, 0x000009eeu, 0x00000488u,
	0x0000002bu, 0x00000477u, 0x000500aau, 0x00000014u, 0x00000490u, 0x00000923u, 0x0000002bu, 0x000500a7u,
	0x00000014u, 0x00000491u, 0x00000164u, 0x00000490u, 0x000500abu, 0x00000014u, 0x00000493u, 0x000008ceu,
	0x0000002bu, 0x000500a7u, 0x00000014u, 0x00000494u, 0x00000491u, 0x00000493u, 0x000500abu, 0x00000014u,
	0x00000496u, 0x000008d8u, 0x0000002bu, 0x000500a7u, 0x00000014u, 0x00000497u, 0x00000494u, 0x00000496u,
	0x000300f7u, 0x00000499u, 0x00000000u, 0x000400fau, 0x00000497u, 0x00000498u, 0x00000499u, 0x000200f8u,
	0x00000498u, 0x000200f9u, 0x0000049du, 0x000200f8u, 0x0000049du, 0x000700f5u, 0x00000009u, 0x0000094eu,
	0x0000002bu, 0x00000498u, 0x000004cbu, 0x000004a0u, 0x000700f5u, 0x00000009u, 0x0000094au, 0x0000002bu,
	0x00000498u, 0x0000098au, 0x000004a0u, 0x000700f5u, 0x00000009u, 0x00000949u, 0x0000002bu, 0x00000498u,
	0x000004cdu, 0x000004a0u, 0x000500b0u, 0x00000014u, 0x000004a4u, 0x00000949u, 0x000008ceu, 0x000400f6u,
	0x0000049fu, 0x000004a0u, 0x00000000u, 0x000400fau, 0x000004a4u, 0x0000049eu, 0x0000049fu, 0x000200f8u,
	0x0000049eu, 0x00050080u, 0x00000009u, 0x000004a8u, 0x0000017du, 0x00000949u, 0x00060041u, 0x00000142u,
	0x000004a9u, 0x00000126u, 0x0000009bu, 0x000004a8u, 0x0006003du, 0x00000009u, 0x000004aau, 0x000004a9u,
	0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x000004aeu, 0x000000f7u, 0x00000949u, 0x00060041u,
	0x00000142u, 0x000004afu, 0x00000126u, 0x0000009bu, 0x000004aeu, 0x0006003du, 0x00000009u, 0x000004b0u,
	0x000004afu, 0x00000002u, 0x00000004u, 0x000500acu, 0x00000014u, 0x000004b2u, 0x000004aau, 0x0000002bu,
	0x000300f7u, 0x000004b4u, 0x00000000u, 0x000400fau, 0x000004b2u, 0x000004b3u, 0x000004b4u, 0x000200f8u,
	0x000004b3u, 0x000500abu, 0x00000014u, 0x000004b7u, 0x000004b0u, 0x0000094au, 0x000400a8u, 0x00000014u,
	0x000004b8u, 0x000004b7u, 0x000300f7u, 0x000004bau, 0x00000000u, 0x000400fau, 0x000004b8u, 0x000004b9u,
	0x000004bau, 0x000200f8u, 0x000004b9u, 0x00050082u, 0x00000009u, 0x000004beu, 0x000008d8u, 0x0000094au,
	0x000500acu, 0x00000014u, 0x000004bfu, 0x000004aau, 0x000004beu, 0x000200f9u, 0x000004bau, 0x000200f8u,
	0x000004bau, 0x000700f5u, 0x00000014u, 0x000004c0u, 0x000004b7u, 0x000004b3u, 0x000004bfu, 0x000004b9u,
	0x000300f7u, 0x000004c2u, 0x00000000u, 0x000400fau, 0x000004c0u, 0x000004c1u, 0x000004c2u, 0x000200f8u,
	0x000004c1u, 0x000500c5u, 0x00000009u, 0x000004c4u, 0x00000923u, 0x00000112u, 0x000200f9u, 0x0000049fu,
	0x000200f8u, 0x000004c2u, 0x00050080u, 0x00000009u, 0x000004c8u, 0x0000094au, 0x000004aau, 0x000200f9u,
	0x000004b4u, 0x000200f8u, 0x000004b4u, 0x000700f5u, 0x00000009u, 0x0000098au, 0x0000094au, 0x0000049eu,
	0x000004c8u, 0x000004c2u, 0x00050080u, 0x00000009u, 0x000004cbu, 0x0000094eu, 0x000004aau, 0x000200f9u,
	0x000004a0u, 0x000200f8u, 0x000004a0u, 0x00050080u, 0x00000009u, 0x000004cdu, 0x00000949u, 0x00000090u,
	0x000200f9u, 0x0000049du, 0x000200f8u, 0x0000049fu, 0x000700f5u, 0x00000009u, 0x00000960u, 0x000009eeu,
	0x0000049du, 0x0000002bu, 0x000004c1u, 0x000700f5u, 0x00000009u, 0x00000958u, 0x00000923u, 0x0000049du,
	0x000004c4u, 0x000004c1u, 0x000500abu, 0x00000014u, 0x000004d0u, 0x0000094eu, 0x000008d8u, 0x000300f7u,
	0x000004d2u, 0x00000000u, 0x000400fau, 0x000004d0u, 0x000004d1u, 0x000004d2u, 0x000200f8u, 0x000004d1u,
	0x000500c5u, 0x00000009u, 0x000004d4u, 0x00000958u, 0x00000112u, 0x000200f9u, 0x000004d2u, 0x000200f8u,
	0x000004d2u, 0x000700f5u, 0x00000009u, 0x0000095au, 0x00000958u, 0x0000049fu, 0x000004d4u, 0x000004d1u,
	0x000600a9u, 0x00000009u, 0x000009efu, 0x000004d0u, 0x0000002bu, 0x00000960u, 0x000200f9u, 0x00000499u,
	0x000200f8u, 0x00000499u, 0x000700f5u, 0x00000009u, 0x0000095bu, 0x000009eeu, 0x0000048au, 0x000009efu,
	0x000004d2u, 0x000700f5u, 0x00000009u, 0x00000959u, 0x00000923u, 0x0000048au, 0x0000095au, 0x000004d2u,
	0x00060041u, 0x00000142u, 0x000004d7u, 0x00000126u, 0x0000009bu, 0x000000c0u, 0x0005003eu, 0x000004d7u,
	0x00000959u, 0x00000002u, 0x00000004u, 0x0005003eu, 0x00000148u, 0x0000095bu, 0x00000002u, 0x00000004u,
	0x00060041u, 0x00000142u, 0x000004ddu, 0x0000012au, 0x0000009bu, 0x0000009bu, 0x0005003eu, 0x000004ddu,
	0x00000959u, 0x00000002u, 0x00000004u, 0x000500aau, 0x00000014u, 0x000004e0u, 0x00000959u, 0x0000002bu,
	0x000600a9u, 0x00000009u, 0x000004e2u, 0x000004e0u, 0x000008d8u, 0x0000002bu, 0x00060041u, 0x00000142u,
	0x000004e3u, 0x0000012au, 0x0000009bu, 0x00000090u, 0x0005003eu, 0x000004e3u, 0x000004e2u, 0x00000002u,
	0x00000004u, 0x00060041u, 0x00000142u, 0x000004e5u, 0x0000012au, 0x0000009bu, 0x000000aeu, 0x0005003eu,
	0x000004e5u, 0x0000002bu, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000004e7u, 0x0000012au,
	0x0000009bu, 0x000000b1u, 0x0005003eu, 0x000004e7u, 0x0000002bu, 0x00000002u, 0x00000004u, 0x00060041u,
	0x00000142u, 0x000004ebu, 0x0000012au, 0x0000009bu, 0x000000b4u, 0x0005003eu, 0x000004ebu, 0x000009c8u,
	0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u, 0x000004efu, 0x0000012au, 0x0000009bu, 0x000000b7u,
	0x0005003eu, 0x000004efu, 0x000009cbu, 0x00000002u, 0x00000004u, 0x000600a9u, 0x00000009u, 0x000004f2u,
	0x00000108u, 0x0000010cu, 0x0000002cu, 0x00060041u, 0x00000142u, 0x000004f3u, 0x0000012au, 0x0000009bu,
	0x000000bau, 0x0005003eu, 0x000004f3u, 0x000004f2u, 0x00000002u, 0x00000004u, 0x00060041u, 0x00000142u,
	0x000004f5u, 0x0000012au, 0x0000009bu, 0x000000bdu, 0x0005003eu, 0x000004f5u, 0x0000002bu, 0x00000002u,
	0x00000004u, 0x0007000cu, 0x00000009u, 0x000004fau, 0x00000001u, 0x00000026u, 0x000004f7u, 0x000009c2u,
	0x000200f9u, 0x000004fcu, 0x000200f8u, 0x000004fcu, 0x000700f5u, 0x00000009u, 0x00000966u, 0x0000002bu,
	0x00000499u, 0x00000508u, 0x000004fdu, 0x000500b0u, 0x00000014u, 0x00000503u, 0x00000966u, 0x000004fau,
	0x000400f6u, 0x000004feu, 0x000004fdu, 0x00000000u, 0x000400fau, 0x00000503u, 0x000004fdu, 0x000004feu,
	0x000200f8u, 0x000004fdu, 0x00060041u, 0x00000142u, 0x00000506u, 0x0000012eu, 0x0000009bu, 0x00000966u,
	0x0005003eu, 0x00000506u, 0x0000002bu, 0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x00000508u,
	0x00000966u, 0x00000090u, 0x000200f9u, 0x000004fcu, 0x000200f8u, 0x000004feu, 0x000500a7u, 0x00000014u,
	0x0000050du, 0x000004e0u, 0x00000496u, 0x000300f7u, 0x0000050fu, 0x00000000u, 0x000400fau, 0x0000050du,
	0x0000050eu, 0x0000050fu, 0x000200f8u, 0x0000050eu, 0x000300f7u, 0x00000512u, 0x00000000u, 0x000400fau,
	0x00000108u, 0x00000511u, 0x0000053au, 0x000200f8u, 0x0000053au, 0x0004007cu, 0x000003cbu, 0x0000053eu,
	0x0000099eu, 0x000200f9u, 0x00000540u, 0x000200f8u, 0x00000540u, 0x000700f5u, 0x00000009u, 0x00000969u,
	0x0000002bu, 0x0000053au, 0x0000058fu, 0x00000543u, 0x000500b0u, 0x00000014u, 0x00000548u, 0x00000969u,
	0x000009ceu, 0x000400f6u, 0x00000542u, 0x00000543u, 0x00000000u, 0x000400fau, 0x00000548u, 0x00000541u,
	0x00000542u, 0x000200f8u, 0x00000541u, 0x00070041u, 0x0000014fu, 0x0000054cu, 0x0000053eu, 0x00000090u,
	0x00000969u, 0x000000c0u, 0x0006003du, 0x0000003au, 0x0000054du, 0x0000054cu, 0x00000002u, 0x00000010u,
	0x0003003eu, 0x00000549u, 0x0000054du, 0x00050041u, 0x00000053u, 0x0000054fu, 0x00000549u, 0x0000010cu,
	0x0004003du, 0x00000009u, 0x00000550u, 0x0000054fu, 0x000300f7u, 0x00000556u, 0x00000000u, 0x000400fau,
	0x00000493u, 0x00000555u, 0x0000055cu, 0x000200f8u, 0x0000055cu, 0x000200f9u, 0x00000556u, 0x000200f8u,
	0x00000555u, 0x00050080u, 0x00000009u, 0x00000559u, 0x0000017du, 0x00000550u, 0x00060041u, 0x00000142u,
	0x0000055au, 0x00000126u, 0x0000009bu, 0x00000559u, 0x0006003du, 0x00000009u, 0x0000055bu, 0x0000055au,
	0x00000002u, 0x00000004u, 0x000200f9u, 0x00000556u, 0x000200f8u, 0x00000556u, 0x000700f5u, 0x00000009u,
	0x0000096bu, 0x0000055bu, 0x00000555u, 0x000008d8u, 0x0000055cu, 0x000300f7u, 0x00000564u, 0x00000000u,
	0x000400fau, 0x00000493u, 0x00000563u, 0x0000056au, 0x000200f8u, 0x0000056au, 0x000200f9u, 0x00000564u,
	0x000200f8u, 0x00000563u, 0x00050080u, 0x00000009u, 0x00000567u, 0x000000f7u, 0x00000550u, 0x00060041u,
	0x00000142u, 0x00000568u, 0x00000126u, 0x0000009bu, 0x00000567u, 0x0006003du, 0x00000009u, 0x00000569u,
	0x00000568u, 0x00000002u, 0x00000004u, 0x000200f9u, 0x00000564u, 0x000200f8u, 0x00000564u, 0x000700f5u,
	0x00000009u, 0x0000096cu, 0x00000569u, 0x00000563u, 0x0000002bu, 0x0000056au, 0x000500acu, 0x00000014u,
	0x0000056du, 0x0000096bu, 0x0000002bu, 0x000300f7u, 0x0000056fu, 0x00000000u, 0x000400fau, 0x0000056du,
	0x0000056eu, 0x0000056fu, 0x000200f8u, 0x0000056eu, 0x00050084u, 0x00000009u, 0x00000572u, 0x00000969u,
	0x00000192u, 0x00050041u, 0x00000053u, 0x00000573u, 0x00000549u, 0x0000002cu, 0x0004003du, 0x00000009u,
	0x00000574u, 0x00000573u, 0x00060041u, 0x00000142u, 0x00000575u, 0x0000012eu, 0x0000009bu, 0x00000572u,
	0x0005003eu, 0x00000575u, 0x00000574u, 0x00000002u, 0x00000004u, 0x00050080u, 0x00000009u, 0x00000579u,
	0x00000572u, 0x0000002cu, 0x00060041u, 0x00000142u, 0x0000057bu, 0x0000012eu, 0x0000009bu, 0x00000579u,
	0x0005003eu, 0x0000057bu, 0x0000096bu, 0x00000002u, 0x00000004u, 0x00050041u, 0x00000053u, 0x0000057cu,
	0x00000549u, 0x0000002bu, 0x0004003du, 0x00000009u, 0x0000057du, 0x0000057cu, 0x000500abu, 0x00000014u,
	0x0000057eu, 0x0000057du, 0x0000002bu, 0x000300f7u, 0x00000580u, 0x00000000u, 0x000400fau, 0x0000057eu,
	0x0000057fu, 0x00000587u, 0x000200f8u, 0x00000587u, 0x00050080u, 0x00000009u, 0x0000058bu, 0x00000572u,
	0x00000074u, 0x00060041u, 0x00000142u, 0x0000058du, 0x0000012eu, 0x0000009bu, 0x0000058bu, 0x0005003eu,
	0x0000058du, 0x0000096cu, 0x00000002u, 0x00000004u, 0x000200f9u, 0x00000580u, 0x000200f8u, 0x0000057fu,
	0x00050080u, 0x00000009u, 0x00000584u, 0x00000572u, 0x00000112u, 0x00060041u, 0x00000142u, 0x00000586u,
	0x0000012eu, 0x0000009bu, 0x00000584u, 0x0005003eu, 0x00000586u, 0x0000096cu, 0x00000002u, 0x00000004u,
	0x000200f9u, 0x00000580u, 0x000200f8u, 0x00000580u, 0x000200f9u, 0x0000056fu, 0x000200f8u, 0x0000056fu,
	0x000200f9u, 0x00000543u, 0x000200f8u, 0x00000543u, 0x00050080u, 0x00000009u, 0x0000058fu, 0x00000969u,
	0x00000090u, 0x000200f9u, 0x00000540u, 0x000200f8u, 0x00000542u, 0x000200f9u, 0x00000512u, 0x000200f8u,
	0x00000511u, 0x000200f9u, 0x00000514u, 0x000200f8u, 0x00000514u, 0x000700f5u, 0x00000009u, 0x00000971u,
	0x0000002bu, 0x00000511u, 0x00000539u, 0x00000515u, 0x000500b0u, 0x00000014u, 0x0000051cu, 0x00000971u,
	0x000009ceu, 0x000400f6u, 0x00000516u, 0x00000515u, 0x00000000u, 0x000400fau, 0x0000051cu, 0x00000515u,
	0x00000516u, 0x000200f8u, 0x00000515u, 0x00050084u, 0x00000009u, 0x0000051fu, 0x00000971u, 0x00000192u,
	0x00050084u, 0x00000009u, 0x00000522u, 0x000008d8u, 0x000001c5u, 0x00060041u, 0x00000142u, 0x00000523u,
	0x0000012eu, 0x0000009bu, 0x0000051fu, 0x0005003eu, 0x00000523u, 0x00000522u, 0x00000002u, 0x00000004u,
	0x00050080u, 0x00000009u, 0x00000527u, 0x0000051fu, 0x0000002cu, 0x00060041u, 0x00000142u, 0x00000528u,
	0x0000012eu, 0x0000009bu, 0x00000527u, 0x0005003eu, 0x00000528u, 0x0000002cu, 0x00000002u, 0x00000004u,
	0x00050080u, 0x00000009u, 0x0000052cu, 0x0000051fu, 0x0000010cu, 0x00060041u, 0x00000142u, 0x0000052du,
	0x0000012eu, 0x0000009bu, 0x0000052cu, 0x0005003eu, 0x0000052du, 0x0000002bu, 0x00000002u, 0x00000004u,
	0x00050080u, 0x00000009u, 0x00000531u, 0x0000051fu, 0x00000074u, 0x00060041u, 0x00000142u, 0x00000532u,
	0x0000012eu, 0x0000009bu, 0x00000531u, 0x0005003eu, 0x00000532u, 0x0000002bu, 0x00000002u, 0x00000004u,
	0x00050080u, 0x00000009u, 0x00000536u, 0x0000051fu, 0x00000112u, 0x00060041u, 0x00000142u, 0x00000537u,
	0x0000012eu, 0x0000009bu, 0x00000536u, 0x0005003eu, 0x00000537u, 0x0000002bu, 0x00000002u, 0x00000004u,
	0x00050080u, 0x00000009u, 0x00000539u, 0x00000971u, 0x00000090u, 0x000200f9u, 0x00000514u, 0x000200f8u,
	0x00000516u, 0x000200f9u, 0x00000512u, 0x000200f8u, 0x00000512u, 0x000200f9u, 0x0000050fu, 0x000200f8u,
	0x0000050fu, 0x000200f9u, 0x00000592u, 0x000200f8u, 0x00000592u, 0x000100fdu, 0x00010038u
};

struct VulkanPipelineCacheUseGuard {
	std::atomic<uint32_t> *users = nullptr;
	VkPipelineCache vk_cache = VK_NULL_HANDLE;

	VulkanPipelineCacheUseGuard(Mutex &p_mutex, VkPipelineCache &p_cache, std::atomic<uint32_t> &p_users) {
		MutexLock lock(p_mutex);
		vk_cache = p_cache;
		if (vk_cache != VK_NULL_HANDLE) {
			p_users.fetch_add(1u, std::memory_order_acq_rel);
			users = &p_users;
		}
	}

	~VulkanPipelineCacheUseGuard() {
		if (users != nullptr) {
			users->fetch_sub(1u, std::memory_order_acq_rel);
		}
	}

	VulkanPipelineCacheUseGuard(const VulkanPipelineCacheUseGuard &) = delete;
	VulkanPipelineCacheUseGuard &operator=(const VulkanPipelineCacheUseGuard &) = delete;
};

struct BdaStatusWordCopyDesc {
	uint64_t src_addr;
	uint64_t dst_addr;
};
static_assert(sizeof(BdaStatusWordCopyDesc) == 16, "BdaStatusWordCopyDesc must be 16 bytes");
static_assert(offsetof(BdaStatusWordCopyDesc, src_addr) == 0, "BdaStatusWordCopyDesc::src_addr offset mismatch");
static_assert(offsetof(BdaStatusWordCopyDesc, dst_addr) == 8, "BdaStatusWordCopyDesc::dst_addr offset mismatch");

// Compiled with: glslangValidator -V --target-env vulkan1.1 | spirv-opt --strip-debug -O | spirv-val --target-env vulkan1.1 (and vulkan1.2)
// Verified via spirv-dis: ONLY OpCapability Shader + PhysicalStorageBufferAddresses (ZERO Int64 / ZERO OpTypeInt 64).
// GLSL source (bda_wave_status_gather_batch.comp):
//   64-lane batched 4-byte word gather across all waves in a single dispatch (1 lane per 32-bit status word).
//   Uses uvec4 descriptor loads (no ArrayStride 16 struct / Aligned 8) and runtime uint[] arrays (matching kBdaScatterCopySpv).
//   #version 450
//   #extension GL_EXT_buffer_reference : require
//   #extension GL_EXT_buffer_reference_uvec2 : require
//   layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
//   layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer DescBuf { uvec4 descs[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SrcU32 { uint data[]; };
//   layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer DstU32 { uint data[]; };
//   layout(push_constant) uniform PushConstants { uvec2 desc_addr; uint word_count; uint pad0; } pc;
//   void main() {
//     uint idx = gl_GlobalInvocationID.x;
//     if (idx >= pc.word_count) { return; }
//     uvec4 d = DescBuf(pc.desc_addr).descs[idx];
//     DstU32(d.zw).data[0u] = SrcU32(d.xy).data[0u];
//   }
// clang-format off
static const uint32_t kBdaWaveStatusGatherBatchSpv[373] = {
	0x07230203u, 0x00010300u, 0x0008000bu, 0x00000043u, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
	0x000014e3u, 0x0009000au, 0x5f565053u, 0x5f52484bu, 0x73796870u, 0x6c616369u, 0x6f74735fu, 0x65676172u,
	0x6675625fu, 0x00726566u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u,
	0x0003000eu, 0x000014e4u, 0x00000001u, 0x0006000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u,
	0x0000000bu, 0x00060010u, 0x00000004u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00040047u,
	0x0000000bu, 0x0000000bu, 0x0000001cu, 0x00030047u, 0x00000012u, 0x00000002u, 0x00050048u, 0x00000012u,
	0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000012u, 0x00000001u, 0x00000023u, 0x00000008u,
	0x00050048u, 0x00000012u, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00040047u, 0x00000027u, 0x00000006u,
	0x00000010u, 0x00030047u, 0x00000028u, 0x00000002u, 0x00040048u, 0x00000028u, 0x00000000u, 0x00000018u,
	0x00050048u, 0x00000028u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000031u, 0x00000006u,
	0x00000004u, 0x00030047u, 0x00000032u, 0x00000002u, 0x00040048u, 0x00000032u, 0x00000000u, 0x00000019u,
	0x00050048u, 0x00000032u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000037u, 0x00000006u,
	0x00000004u, 0x00030047u, 0x00000038u, 0x00000002u, 0x00040048u, 0x00000038u, 0x00000000u, 0x00000018u,
	0x00050048u, 0x00000038u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000040u, 0x0000000bu,
	0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u,
	0x00000020u, 0x00000000u, 0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000au,
	0x00000001u, 0x00000009u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu, 0x00000006u,
	0x0000000cu, 0x00000000u, 0x00040020u, 0x0000000du, 0x00000001u, 0x00000006u, 0x00040017u, 0x00000011u,
	0x00000006u, 0x00000002u, 0x0005001eu, 0x00000012u, 0x00000011u, 0x00000006u, 0x00000006u, 0x00040020u,
	0x00000013u, 0x00000009u, 0x00000012u, 0x0004003bu, 0x00000013u, 0x00000014u, 0x00000009u, 0x00040015u,
	0x00000015u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000015u, 0x00000016u, 0x00000001u, 0x00040020u,
	0x00000017u, 0x00000009u, 0x00000006u, 0x00020014u, 0x0000001au, 0x00040017u, 0x0000001fu, 0x00000006u,
	0x00000004u, 0x0004002bu, 0x00000015u, 0x00000022u, 0x00000000u, 0x00040020u, 0x00000023u, 0x00000009u,
	0x00000011u, 0x00030027u, 0x00000026u, 0x000014e5u, 0x0003001du, 0x00000027u, 0x0000001fu, 0x0003001eu,
	0x00000028u, 0x00000027u, 0x00040020u, 0x00000026u, 0x000014e5u, 0x00000028u, 0x00040020u, 0x0000002bu,
	0x000014e5u, 0x0000001fu, 0x00030027u, 0x00000030u, 0x000014e5u, 0x0003001du, 0x00000031u, 0x00000006u,
	0x0003001eu, 0x00000032u, 0x00000031u, 0x00040020u, 0x00000030u, 0x000014e5u, 0x00000032u, 0x00030027u,
	0x00000036u, 0x000014e5u, 0x0003001du, 0x00000037u, 0x00000006u, 0x0003001eu, 0x00000038u, 0x00000037u,
	0x00040020u, 0x00000036u, 0x000014e5u, 0x00000038u, 0x00040020u, 0x0000003au, 0x000014e5u, 0x00000006u,
	0x0004002bu, 0x00000006u, 0x0000003eu, 0x00000040u, 0x0004002bu, 0x00000006u, 0x0000003fu, 0x00000001u,
	0x0006002cu, 0x00000009u, 0x00000040u, 0x0000003eu, 0x0000003fu, 0x0000003fu, 0x00050036u, 0x00000002u,
	0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x000300f7u, 0x00000041u, 0x00000000u,
	0x000300fbu, 0x0000000cu, 0x00000042u, 0x000200f8u, 0x00000042u, 0x00050041u, 0x0000000du, 0x0000000eu,
	0x0000000bu, 0x0000000cu, 0x0004003du, 0x00000006u, 0x0000000fu, 0x0000000eu, 0x00050041u, 0x00000017u,
	0x00000018u, 0x00000014u, 0x00000016u, 0x0004003du, 0x00000006u, 0x00000019u, 0x00000018u, 0x000500aeu,
	0x0000001au, 0x0000001bu, 0x0000000fu, 0x00000019u, 0x000300f7u, 0x0000001du, 0x00000000u, 0x000400fau,
	0x0000001bu, 0x0000001cu, 0x0000001du, 0x000200f8u, 0x0000001cu, 0x000200f9u, 0x00000041u, 0x000200f8u,
	0x0000001du, 0x00050041u, 0x00000023u, 0x00000024u, 0x00000014u, 0x00000022u, 0x0004003du, 0x00000011u,
	0x00000025u, 0x00000024u, 0x0004007cu, 0x00000026u, 0x00000029u, 0x00000025u, 0x00060041u, 0x0000002bu,
	0x0000002cu, 0x00000029u, 0x00000022u, 0x0000000fu, 0x0006003du, 0x0000001fu, 0x0000002du, 0x0000002cu,
	0x00000002u, 0x00000010u, 0x0007004fu, 0x00000011u, 0x0000002fu, 0x0000002du, 0x0000002du, 0x00000002u,
	0x00000003u, 0x0004007cu, 0x00000030u, 0x00000033u, 0x0000002fu, 0x0007004fu, 0x00000011u, 0x00000035u,
	0x0000002du, 0x0000002du, 0x00000000u, 0x00000001u, 0x0004007cu, 0x00000036u, 0x00000039u, 0x00000035u,
	0x00060041u, 0x0000003au, 0x0000003bu, 0x00000039u, 0x00000022u, 0x00000022u, 0x0006003du, 0x00000006u,
	0x0000003cu, 0x0000003bu, 0x00000002u, 0x00000004u, 0x00060041u, 0x0000003au, 0x0000003du, 0x00000033u,
	0x00000022u, 0x00000022u, 0x0005003eu, 0x0000003du, 0x0000003cu, 0x00000002u, 0x00000004u, 0x000200f9u,
	0x00000041u, 0x000200f8u, 0x00000041u, 0x000100fdu, 0x00010038u,
};
// clang-format on

} // namespace

static bool _bda_needs_full_post_barrier(const VkPhysicalDeviceProperties &p_props) {
	static constexpr uint32_t VENDOR_ID_QUALCOMM = 0x5143u;
	const NativeDrainDiagnostic::EnvironmentValue env_val("ANGE_VFX_BDA_FULL_BARRIER");
	const char *env = env_val.get();
	if (env != nullptr && env[0] != '\0') {
		if (env[0] == '1' && env[1] == '\0') {
			static std::atomic<bool> s_logged_env_on{ false };
			if (!s_logged_env_on.load(std::memory_order_relaxed) &&
					!s_logged_env_on.exchange(true, std::memory_order_relaxed)) {
				print_line("[VULKAN_BDA] full_post_barrier=1 reason=env");
			}
			return true;
		}
		if (env[0] == '0' && env[1] == '\0') {
			static std::atomic<bool> s_logged_env_off{ false };
			if (!s_logged_env_off.load(std::memory_order_relaxed) &&
					!s_logged_env_off.exchange(true, std::memory_order_relaxed)) {
				print_line("[VULKAN_BDA] full_post_barrier=0 reason=env");
			}
			return false;
		}
	}
	const bool is_qualcomm_vk11 = (p_props.vendorID == VENDOR_ID_QUALCOMM && p_props.apiVersion < VK_API_VERSION_1_2);
	if (is_qualcomm_vk11) {
		static std::atomic<bool> s_logged_auto{ false };
		if (!s_logged_auto.load(std::memory_order_relaxed) &&
				!s_logged_auto.exchange(true, std::memory_order_relaxed)) {
			print_line(vformat("[VULKAN_BDA] full_post_barrier=1 reason=qualcomm_vk11 api=%d.%d vendor=0x%x",
					int64_t(VK_API_VERSION_MAJOR(p_props.apiVersion)),
					int64_t(VK_API_VERSION_MINOR(p_props.apiVersion)),
					int64_t(p_props.vendorID)));
		}
	}
	return is_qualcomm_vk11;
}

static void _emit_bda_full_post_barrier(VkCommandBuffer p_vk_cmd_buffer) {
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	vkCmdPipelineBarrier(
			p_vk_cmd_buffer,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			0, 1, &mb, 0, nullptr, 0, nullptr);
}

static bool _bda_disabled_by_driver_errata(const VkPhysicalDeviceProperties &p_props) {
	static constexpr uint32_t VENDOR_ID_QUALCOMM = 0x5143u;
	const NativeDrainDiagnostic::EnvironmentValue force_env_val("ANGE_VFX_FORCE_QUALCOMM_VK11_BDA");
	const char *force_env = force_env_val.get();
	if (force_env != nullptr && force_env[0] == '1' && force_env[1] == '\0') {
		static std::atomic<bool> s_logged_force{ false };
		if (!s_logged_force.load(std::memory_order_relaxed) &&
				!s_logged_force.exchange(true, std::memory_order_relaxed)) {
			print_line("[VULKAN_BDA] driver_errata_override=1 reason=env");
		}
		return false;
	}
	// Adreno 730 / AdrenoVK 0615.95 on Vulkan 1.1 (shaderInt64=0) exhibits multi-word
	// status_ring_fault / owner=C04 corruption under the uvec4 BDA kernels even with full
	// post-dispatch compute->ALL_COMMANDS barriers. Disabling BDA clears 4/4 faults to 0/4
	// and lowers RSS by ~41-47 MB while keeping BDA active on Adreno 830 / Mali (Vk 1.2+).
	const bool is_qualcomm_vk11 = (p_props.vendorID == VENDOR_ID_QUALCOMM && p_props.apiVersion < VK_API_VERSION_1_2);
	if (is_qualcomm_vk11) {
		static std::atomic<bool> s_logged_errata{ false };
		if (!s_logged_errata.load(std::memory_order_relaxed) &&
				!s_logged_errata.exchange(true, std::memory_order_relaxed)) {
			const String msg = vformat("[VULKAN_BDA] disabled_reason=qualcomm_vk11_errata api=%d.%d vendor=0x%x device=0x%x driver=0x%x",
					int64_t(VK_API_VERSION_MAJOR(p_props.apiVersion)),
					int64_t(VK_API_VERSION_MINOR(p_props.apiVersion)),
					int64_t(p_props.vendorID),
					int64_t(p_props.deviceID),
					int64_t(p_props.driverVersion));
#ifdef ANDROID_ENABLED
			__android_log_print(ANDROID_LOG_INFO, "godot", "%s", msg.utf8().get_data());
#endif
			print_line(msg);
		}
	}
	return is_qualcomm_vk11;
}

void RenderingDeviceDriverVulkan::_probe_bda_transfer_capability() {
	bda_transfer_capable = false;
	qualcomm_vk11_barrier_errata = false;
	// Local rendering devices never use the BDA transfer/guard/gather kernels;
	// keep them on the standard transfer command fallback path.
	if (is_local_rendering_device()) {
		return;
	}
	{
		static constexpr uint32_t VENDOR_ID_QUALCOMM = 0x5143u;
		const NativeDrainDiagnostic::EnvironmentValue qcom_env_val("ANGE_VFX_QCOM_VK11_FULL_BARRIER");
		const char *qcom_env = qcom_env_val.get();
		bool qcom_full = (physical_device_properties.vendorID == VENDOR_ID_QUALCOMM && physical_device_properties.apiVersion < VK_API_VERSION_1_2);
		const char *qcom_reason = "auto_qualcomm_vk11";
		if (qcom_env != nullptr && qcom_env[0] != '\0') {
			if (qcom_env[0] == '1' && qcom_env[1] == '\0') {
				qcom_full = true;
				qcom_reason = "env_on";
			} else if (qcom_env[0] == '0' && qcom_env[1] == '\0') {
				qcom_full = false;
				qcom_reason = "env_off";
			}
		}
		qualcomm_vk11_barrier_errata = qcom_full;
		if (qualcomm_vk11_barrier_errata || (qcom_env != nullptr && qcom_env[0] == '0' && qcom_env[1] == '\0')) {
			static std::atomic<bool> s_logged_qcom_vk11{ false };
			if (!s_logged_qcom_vk11.exchange(true, std::memory_order_relaxed)) {
				const String msg = vformat("[VULKAN_QCOM_VK11] full_compute_barrier=%d reason=%s api=%d.%d vendor=0x%x device=0x%x driver=0x%x",
						int64_t(qualcomm_vk11_barrier_errata ? 1 : 0),
						qcom_reason,
						int64_t(VK_API_VERSION_MAJOR(physical_device_properties.apiVersion)),
						int64_t(VK_API_VERSION_MINOR(physical_device_properties.apiVersion)),
						int64_t(physical_device_properties.vendorID),
						int64_t(physical_device_properties.deviceID),
						int64_t(physical_device_properties.driverVersion));
#ifdef ANDROID_ENABLED
				__android_log_print(ANDROID_LOG_INFO, "godot", "%s", msg.utf8().get_data());
#endif
				print_line(msg);
			}
		}
	}
	const NativeDrainDiagnostic::EnvironmentValue disable_bda_env_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *disable_bda_env = disable_bda_env_val.get();
	const bool disabled_env = (disable_bda_env != nullptr && disable_bda_env[0] == '1' && disable_bda_env[1] == '\0');
	const bool disabled_errata = !disabled_env && _bda_disabled_by_driver_errata(physical_device_properties);
	const uint32_t api_ver = physical_device_properties.apiVersion;
	const PFN_vkGetBufferDeviceAddress get_bda_fn = device_functions.GetBufferDeviceAddress;
	const bool has_get_bda = (get_bda_fn != nullptr);
	const bool has_bda_api = (api_ver >= VK_API_VERSION_1_2) || enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
	bda_transfer_capable = !disabled_env && !disabled_errata && buffer_device_address_support && has_bda_api && has_get_bda;
}

bool RenderingDeviceDriverVulkan::_ensure_bda_transfer_pipelines_initialized() {
	if (is_local_rendering_device()) {
		return false;
	}
	const uint8_t state = bda_pipelines_init_state.load(std::memory_order_acquire);
	if (likely(state != 0u)) {
		return state == 1u;
	}
	MutexLock lock(bda_transfer_init_mutex);
	const uint8_t locked_state = bda_pipelines_init_state.load(std::memory_order_relaxed);
	if (locked_state != 0u) {
		return locked_state == 1u;
	}
	_initialize_bda_transfer_pipelines_locked();
	bda_pipelines_init_state.store(bda_transfer_supported ? 1u : 2u, std::memory_order_release);
	return bda_transfer_supported;
}

void RenderingDeviceDriverVulkan::_initialize_bda_transfer_pipelines_locked() {
	bda_transfer_supported = false;
	if (is_local_rendering_device()) {
		return;
	}
	const NativeDrainDiagnostic::EnvironmentValue disable_bda_env_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *disable_bda_env = disable_bda_env_val.get();
	const bool disabled_env = (disable_bda_env != nullptr && disable_bda_env[0] == '1' && disable_bda_env[1] == '\0');
	const uint32_t api_ver = physical_device_properties.apiVersion;
	const PFN_vkGetBufferDeviceAddress get_bda_fn = device_functions.GetBufferDeviceAddress;
	const bool has_get_bda = (get_bda_fn != nullptr);
	const bool has_int64 = (requested_device_features.shaderInt64 == VK_TRUE);
	const bool disabled_errata = !disabled_env && _bda_disabled_by_driver_errata(physical_device_properties);

	auto log_boot_status = [&](const String &p_fail_summary, const char *p_primary_stage, VkResult p_primary_res) {
		// Only emit WARN_PRINT when core BDA transfer initialization fails and falls back
		// to transfer commands; optional auxiliary pipeline failures are folded into the
		// single one-shot boot summary below to avoid noisy warnings on older drivers.
		if (!p_fail_summary.is_empty() && !bda_transfer_supported) {
#ifdef ANDROID_ENABLED
			__android_log_print(ANDROID_LOG_WARN, "godot",
					"[VULKAN_BDA] init failed stage=%s vk_result=%d details=%s (falling back to transfer commands)",
					p_primary_stage != nullptr ? p_primary_stage : "unknown",
					int(p_primary_res),
					p_fail_summary.utf8().get_data());
#endif
			WARN_PRINT(vformat("[VULKAN_BDA] init failed stage=%s vk_result=%d details=%s (falling back to transfer commands)",
					p_primary_stage != nullptr ? p_primary_stage : "unknown",
					int(p_primary_res),
					p_fail_summary));
		}
		const int p_copy = bda_scatter_copy_pipeline != VK_NULL_HANDLE ? 1 : 0;
		const int p_clear = bda_bulk_clear_pipeline != VK_NULL_HANDLE ? 1 : 0;
		const int p_guard = bda_particles_external_guard_fused_pipeline != VK_NULL_HANDLE ? 1 : 0;
		const int p_gather = bda_wave_status_gather_batch_pipeline != VK_NULL_HANDLE ? 1 : 0;
		const String aux_suffix = (!p_fail_summary.is_empty() && bda_transfer_supported)
				? vformat(" aux_fail=%s", p_fail_summary)
				: String();
		const String summary = vformat("[VULKAN_BDA] active=%d api=0x%x bda=%d int64=%d get_bda=%d disabled_env=%d disabled_errata=%d pipes=%d%d%d%d%s",
				bda_transfer_supported ? 1 : 0,
				int64_t(api_ver),
				buffer_device_address_support ? 1 : 0,
				has_int64 ? 1 : 0,
				has_get_bda ? 1 : 0,
				disabled_env ? 1 : 0,
				disabled_errata ? 1 : 0,
				p_copy, p_clear, p_guard, p_gather,
				aux_suffix);
#ifdef ANDROID_ENABLED
		__android_log_print(ANDROID_LOG_INFO, "godot", "%s", summary.utf8().get_data());
		print_verbose(summary);
#else
		print_line(summary);
#endif
	};

	const bool has_bda_api = (api_ver >= VK_API_VERSION_1_2) || enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
	if (disabled_env ||
			disabled_errata ||
			!buffer_device_address_support ||
			!has_bda_api ||
			!has_get_bda) {
		log_boot_status(String(), nullptr, VK_SUCCESS);
		return;
	}

	RenderingDeviceDriver::ScopedScudoPurgeDefer scudo_defer;

	VkPushConstantRange pc_range = {};
	pc_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	pc_range.offset = 0;
	pc_range.size = sizeof(BdaTransferPushConstants);

	VkPipelineLayoutCreateInfo layout_info = {};
	layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges = &pc_range;

	VkResult layout_res = vkCreatePipelineLayout(vk_device, &layout_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_LAYOUT), &bda_transfer_pipeline_layout);
	if (layout_res != VK_SUCCESS) {
		bda_transfer_pipeline_layout = VK_NULL_HANDLE;
		log_boot_status(vformat("vkCreatePipelineLayout(%d)", int(layout_res)), "vkCreatePipelineLayout", layout_res);
		return;
	}

	// Coalesced uvec4 BDA kernels (SPIR-V 1.3 / Vulkan 1.1+, ZERO OpCapability Int64):
	// - kBdaScatterCopySpv: scatter copies + small zero-clears (<= 1 KiB) in 256 B sub-warp chunks.
	// - kBdaBulkClearSpv: bulk zero-clears (> 1 KiB) in 4 KiB 64-lane full-warp chunks.
	// - kBdaParticlesExternalGuardFusedSpv: batched fused MODE_INIT_FINALIZE ParticlesExternalGuard (64 items/WG).
	// - kBdaWaveStatusGatherBatchSpv: 64-lane batched 4-byte word gather across all waves in 1 dispatch.
	struct BdaKernelSpec {
		const uint32_t *spv = nullptr;
		size_t spv_bytes = 0;
		const char *name = nullptr;
		VkPipeline *out_pipeline = nullptr;
	};
	const BdaKernelSpec specs[4] = {
		{ kBdaScatterCopySpv, sizeof(kBdaScatterCopySpv), "bda_scatter_copy", &bda_scatter_copy_pipeline },
		{ kBdaBulkClearSpv, sizeof(kBdaBulkClearSpv), "bda_bulk_clear", &bda_bulk_clear_pipeline },
		{ kBdaParticlesExternalGuardFusedSpv, sizeof(kBdaParticlesExternalGuardFusedSpv), "bda_particles_external_guard_fused", &bda_particles_external_guard_fused_pipeline },
		{ kBdaWaveStatusGatherBatchSpv, sizeof(kBdaWaveStatusGatherBatchSpv), "bda_wave_status_gather_batch", &bda_wave_status_gather_batch_pipeline },
	};

	VkShaderModule mods[4] = {};
	VkComputePipelineCreateInfo pipe_infos[4] = {};
	VkPipeline out_pipes[4] = {};
	VkResult fail_results[4] = { VK_SUCCESS, VK_SUCCESS, VK_SUCCESS, VK_SUCCESS };
	uint32_t valid_indices[4] = {};
	uint32_t valid_count = 0u;

	for (uint32_t i = 0u; i < 4u; ++i) {
		VkShaderModuleCreateInfo mod_info = {};
		mod_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		mod_info.codeSize = specs[i].spv_bytes;
		mod_info.pCode = specs[i].spv;
		VkResult mod_res = vkCreateShaderModule(vk_device, &mod_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE), &mods[i]);
		if (mod_res != VK_SUCCESS) {
			mods[i] = VK_NULL_HANDLE;
			fail_results[i] = mod_res;
			continue;
		}
		pipe_infos[i] = {};
		pipe_infos[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		pipe_infos[i].stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		pipe_infos[i].stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		pipe_infos[i].stage.module = mods[i];
		pipe_infos[i].stage.pName = "main";
		pipe_infos[i].layout = bda_transfer_pipeline_layout;
		valid_indices[valid_count++] = i;
	}

	if (valid_count > 0u) {
		VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
		VkPipelineCache vk_cache = cache_guard.vk_cache;
#ifdef ANDROID_ENABLED
		const bool lock_vendor = true;
#else
		const bool lock_vendor = serialize_pipeline_compiles;
#endif
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.lock();
		}

		VkComputePipelineCreateInfo miss_infos[4] = {};
		uint32_t miss_indices[4] = {};
		VkPipeline miss_pipes[4] = {};
		uint32_t miss_count = 0u;

		for (uint32_t v = 0u; v < valid_count; ++v) {
			const uint32_t idx = valid_indices[v];
			bool cache_hit = false;
			if (pipeline_cache_control_support && vk_cache != VK_NULL_HANDLE) {
				VkComputePipelineCreateInfo probe_ci = pipe_infos[idx];
				probe_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
				VkPipeline probed = VK_NULL_HANDLE;
				VkResult probe_err = vkCreateComputePipelines(vk_device, vk_cache, 1, &probe_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &probed);
				if (probe_err == VK_SUCCESS && probed != VK_NULL_HANDLE) {
					out_pipes[idx] = probed;
					cache_hit = true;
					pipeline_cache_hits.fetch_add(1u, std::memory_order_relaxed);
				}
			}
			if (!cache_hit) {
				pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
				miss_indices[miss_count] = idx;
				miss_infos[miss_count] = pipe_infos[idx];
				++miss_count;
			}
		}

		if (miss_count > 0u) {
			active_pipeline_compiles.fetch_add(1u, std::memory_order_acq_rel);
			VkResult batch_res = vkCreateComputePipelines(vk_device, vk_cache, miss_count, miss_infos, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), miss_pipes);
			uint32_t created_misses = 0u;
			for (uint32_t m = 0u; m < miss_count; ++m) {
				const uint32_t idx = miss_indices[m];
				if (miss_pipes[m] != VK_NULL_HANDLE) {
					out_pipes[idx] = miss_pipes[m];
					++created_misses;
				} else if (batch_res != VK_SUCCESS) {
					// Capture exact per-pipeline VkResult for every failure instead of masking
					// subsequent failures behind the first one.
					VkPipeline retry_pipe = VK_NULL_HANDLE;
					VkResult single_res = vkCreateComputePipelines(vk_device, vk_cache, 1, &pipe_infos[idx], VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &retry_pipe);
					if (single_res == VK_SUCCESS && retry_pipe != VK_NULL_HANDLE) {
						out_pipes[idx] = retry_pipe;
						++created_misses;
					} else {
						fail_results[idx] = single_res != VK_SUCCESS ? single_res : batch_res;
					}
				} else {
					fail_results[idx] = VK_ERROR_UNKNOWN;
				}
			}
			active_pipeline_compiles.fetch_sub(1u, std::memory_order_acq_rel);
			if (created_misses > 0u && vk_cache != VK_NULL_HANDLE) {
				prewarm_dirty_pipelines.fetch_add(created_misses, std::memory_order_release);
			}
		}

		if (lock_vendor) {
			vendor_pipeline_compile_mutex.unlock();
		}
	}

	String fail_summary;
	const char *first_fail_stage = nullptr;
	VkResult first_fail_res = VK_SUCCESS;
	for (uint32_t i = 0u; i < 4u; ++i) {
		if (mods[i] != VK_NULL_HANDLE) {
			vkDestroyShaderModule(vk_device, mods[i], VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE));
		}
		*(specs[i].out_pipeline) = out_pipes[i];
		if (out_pipes[i] == VK_NULL_HANDLE) {
			const VkResult r = fail_results[i] != VK_SUCCESS ? fail_results[i] : VK_ERROR_UNKNOWN;
			if (first_fail_stage == nullptr) {
				first_fail_stage = specs[i].name;
				first_fail_res = r;
			}
			if (!fail_summary.is_empty()) {
				fail_summary += ",";
			}
			fail_summary += vformat("%s(%d)", specs[i].name, int(r));
		}
	}

	if (bda_scatter_copy_pipeline != VK_NULL_HANDLE) {
		bda_transfer_supported = true;
		(void)_bda_needs_full_post_barrier(physical_device_properties);
		// Surface ALL auxiliary BDA compute pipeline failures (e.g. driver SPIR-V link errors)
		// without disabling core scatter-copy support.
		log_boot_status(fail_summary, first_fail_stage, first_fail_res);
	} else {
		_destroy_bda_transfer_pipelines_locked();
		log_boot_status(fail_summary.is_empty() ? String("vkCreateComputePipelines(-13)") : fail_summary,
				first_fail_stage != nullptr ? first_fail_stage : "vkCreateComputePipelines",
				first_fail_res != VK_SUCCESS ? first_fail_res : VK_ERROR_UNKNOWN);
	}
}

void RenderingDeviceDriverVulkan::_destroy_bda_transfer_pipelines_locked() {
	bda_transfer_supported = false;
	if (vk_device == VK_NULL_HANDLE) {
		bda_scatter_copy_pipeline = VK_NULL_HANDLE;
		bda_bulk_clear_pipeline = VK_NULL_HANDLE;
		bda_particles_external_guard_fused_pipeline = VK_NULL_HANDLE;
		bda_wave_status_gather_batch_pipeline = VK_NULL_HANDLE;
		bda_transfer_pipeline_layout = VK_NULL_HANDLE;
		return;
	}
	if (bda_scatter_copy_pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(vk_device, bda_scatter_copy_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
		bda_scatter_copy_pipeline = VK_NULL_HANDLE;
	}
	if (bda_bulk_clear_pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(vk_device, bda_bulk_clear_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
		bda_bulk_clear_pipeline = VK_NULL_HANDLE;
	}
	if (bda_particles_external_guard_fused_pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(vk_device, bda_particles_external_guard_fused_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
		bda_particles_external_guard_fused_pipeline = VK_NULL_HANDLE;
	}
	if (bda_wave_status_gather_batch_pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(vk_device, bda_wave_status_gather_batch_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
		bda_wave_status_gather_batch_pipeline = VK_NULL_HANDLE;
	}
	if (bda_transfer_pipeline_layout != VK_NULL_HANDLE) {
		vkDestroyPipelineLayout(vk_device, bda_transfer_pipeline_layout, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_LAYOUT));
		bda_transfer_pipeline_layout = VK_NULL_HANDLE;
	}
}

void RenderingDeviceDriverVulkan::_destroy_bda_transfer_pipelines() {
	MutexLock lock(bda_transfer_init_mutex);
	bda_transfer_capable = false;
	bda_pipelines_init_state.store(2u, std::memory_order_release);
	_destroy_bda_transfer_pipelines_locked();
}

static void _convert_subpass_attachments(const VkAttachmentReference2 *p_attachment_references_2, uint32_t p_attachment_references_count, TightLocalVector<VkAttachmentReference> &r_attachment_references) {
	r_attachment_references.resize(p_attachment_references_count);
	for (uint32_t i = 0; i < p_attachment_references_count; i++) {
		// Legacy render passes cannot specify an input aspect mask.
		r_attachment_references[i].attachment = p_attachment_references_2[i].attachment;
		r_attachment_references[i].layout = p_attachment_references_2[i].layout;
	}
}

VkResult RenderingDeviceDriverVulkan::_create_render_pass(VkDevice p_device, const VkRenderPassCreateInfo2 *p_create_info, const VkAllocationCallbacks *p_allocator, VkRenderPass *p_render_pass) {
	if (device_functions.CreateRenderPass2KHR != nullptr) {
		return device_functions.CreateRenderPass2KHR(p_device, p_create_info, p_allocator, p_render_pass);
	} else {
		// Compatibility fallback with regular create render pass but by converting the inputs from the newer version to the older one.
		TightLocalVector<VkAttachmentDescription> attachments;
		attachments.resize(p_create_info->attachmentCount);
		for (uint32_t i = 0; i < p_create_info->attachmentCount; i++) {
			// Ignores sType and pNext from the attachment.
			const VkAttachmentDescription2 &src = p_create_info->pAttachments[i];
			VkAttachmentDescription &dst = attachments[i];
			dst.flags = src.flags;
			dst.format = src.format;
			dst.samples = src.samples;
			dst.loadOp = src.loadOp;
			dst.storeOp = src.storeOp;
			dst.stencilLoadOp = src.stencilLoadOp;
			dst.stencilStoreOp = src.stencilStoreOp;
			dst.initialLayout = src.initialLayout;
			dst.finalLayout = src.finalLayout;
		}

		const uint32_t attachment_vectors_per_subpass = 4;
		TightLocalVector<TightLocalVector<VkAttachmentReference>> subpasses_attachments;
		TightLocalVector<VkSubpassDescription> subpasses;
		subpasses_attachments.resize(p_create_info->subpassCount * attachment_vectors_per_subpass);
		subpasses.resize(p_create_info->subpassCount);

		for (uint32_t i = 0; i < p_create_info->subpassCount; i++) {
			const uint32_t vector_base_index = i * attachment_vectors_per_subpass;
			const uint32_t input_attachments_index = vector_base_index + 0;
			const uint32_t color_attachments_index = vector_base_index + 1;
			const uint32_t resolve_attachments_index = vector_base_index + 2;
			const uint32_t depth_attachment_index = vector_base_index + 3;
			_convert_subpass_attachments(p_create_info->pSubpasses[i].pInputAttachments, p_create_info->pSubpasses[i].inputAttachmentCount, subpasses_attachments[input_attachments_index]);
			_convert_subpass_attachments(p_create_info->pSubpasses[i].pColorAttachments, p_create_info->pSubpasses[i].colorAttachmentCount, subpasses_attachments[color_attachments_index]);
			_convert_subpass_attachments(p_create_info->pSubpasses[i].pResolveAttachments, (p_create_info->pSubpasses[i].pResolveAttachments != nullptr) ? p_create_info->pSubpasses[i].colorAttachmentCount : 0, subpasses_attachments[resolve_attachments_index]);
			_convert_subpass_attachments(p_create_info->pSubpasses[i].pDepthStencilAttachment, (p_create_info->pSubpasses[i].pDepthStencilAttachment != nullptr) ? 1 : 0, subpasses_attachments[depth_attachment_index]);

			// Ignores sType and pNext from the subpass.
			const VkSubpassDescription2 &src_subpass = p_create_info->pSubpasses[i];
			VkSubpassDescription &dst_subpass = subpasses[i];
			dst_subpass.flags = src_subpass.flags;
			dst_subpass.pipelineBindPoint = src_subpass.pipelineBindPoint;
			dst_subpass.inputAttachmentCount = src_subpass.inputAttachmentCount;
			dst_subpass.pInputAttachments = subpasses_attachments[input_attachments_index].ptr();
			dst_subpass.colorAttachmentCount = src_subpass.colorAttachmentCount;
			dst_subpass.pColorAttachments = subpasses_attachments[color_attachments_index].ptr();
			dst_subpass.pResolveAttachments = subpasses_attachments[resolve_attachments_index].ptr();
			dst_subpass.pDepthStencilAttachment = subpasses_attachments[depth_attachment_index].ptr();
			dst_subpass.preserveAttachmentCount = src_subpass.preserveAttachmentCount;
			dst_subpass.pPreserveAttachments = src_subpass.pPreserveAttachments;
		}

		TightLocalVector<VkSubpassDependency> dependencies;
		dependencies.resize(p_create_info->dependencyCount);

		for (uint32_t i = 0; i < p_create_info->dependencyCount; i++) {
			// Ignores sType and pNext from the dependency, and viewMask which is currently unused.
			const VkSubpassDependency2 &src_dependency = p_create_info->pDependencies[i];
			VkSubpassDependency &dst_dependency = dependencies[i];
			dst_dependency.srcSubpass = src_dependency.srcSubpass;
			dst_dependency.dstSubpass = src_dependency.dstSubpass;
			dst_dependency.srcStageMask = src_dependency.srcStageMask;
			dst_dependency.dstStageMask = src_dependency.dstStageMask;
			dst_dependency.srcAccessMask = src_dependency.srcAccessMask;
			dst_dependency.dstAccessMask = src_dependency.dstAccessMask;
			dst_dependency.dependencyFlags = src_dependency.dependencyFlags;
		}

		VkRenderPassCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		create_info.pNext = p_create_info->pNext;
		create_info.flags = p_create_info->flags;
		create_info.attachmentCount = attachments.size();
		create_info.pAttachments = attachments.ptr();
		create_info.subpassCount = subpasses.size();
		create_info.pSubpasses = subpasses.ptr();
		create_info.dependencyCount = dependencies.size();
		create_info.pDependencies = dependencies.ptr();
		return vkCreateRenderPass(vk_device, &create_info, p_allocator, p_render_pass);
	}
}

bool RenderingDeviceDriverVulkan::_release_image_semaphore(CommandQueue *p_command_queue, uint32_t p_semaphore_index, bool p_release_on_swap_chain) {
	SwapChain *swap_chain = p_command_queue->image_semaphores_swap_chains[p_semaphore_index];
	if (swap_chain != nullptr) {
		// Clear the swap chain from the command queue's vector.
		p_command_queue->image_semaphores_swap_chains[p_semaphore_index] = nullptr;

		if (p_release_on_swap_chain) {
			// Remove the acquired semaphore from the swap chain's vectors.
			for (uint32_t i = 0; i < swap_chain->command_queues_acquired.size(); i++) {
				if (swap_chain->command_queues_acquired[i] == p_command_queue && swap_chain->command_queues_acquired_semaphores[i] == p_semaphore_index) {
					swap_chain->command_queues_acquired.remove_at(i);
					swap_chain->command_queues_acquired_semaphores.remove_at(i);
					break;
				}
			}
		}

		return true;
	}

	return false;
}

bool RenderingDeviceDriverVulkan::_recreate_image_semaphore(CommandQueue *p_command_queue, uint32_t p_semaphore_index, bool p_release_on_swap_chain) {
	_release_image_semaphore(p_command_queue, p_semaphore_index, p_release_on_swap_chain);

	VkSemaphore semaphore;
	VkSemaphoreCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkResult err = vkCreateSemaphore(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE), &semaphore);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, false, vformat("Couldn't create Vulkan semaphore (VkResult error %d).", err));

	// Indicate the semaphore is free again and destroy the previous one before storing the new one.
	vkDestroySemaphore(vk_device, p_command_queue->image_semaphores[p_semaphore_index], VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE));

	p_command_queue->image_semaphores[p_semaphore_index] = semaphore;
	p_command_queue->free_image_semaphores.push_back(p_semaphore_index);

	return true;
}
// Debug marker extensions.
VkDebugReportObjectTypeEXT RenderingDeviceDriverVulkan::_convert_to_debug_report_objectType(VkObjectType p_object_type) {
	switch (p_object_type) {
		case VK_OBJECT_TYPE_UNKNOWN:
			return VK_DEBUG_REPORT_OBJECT_TYPE_UNKNOWN_EXT;
		case VK_OBJECT_TYPE_INSTANCE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_INSTANCE_EXT;
		case VK_OBJECT_TYPE_PHYSICAL_DEVICE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_PHYSICAL_DEVICE_EXT;
		case VK_OBJECT_TYPE_DEVICE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_EXT;
		case VK_OBJECT_TYPE_QUEUE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_QUEUE_EXT;
		case VK_OBJECT_TYPE_SEMAPHORE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SEMAPHORE_EXT;
		case VK_OBJECT_TYPE_COMMAND_BUFFER:
			return VK_DEBUG_REPORT_OBJECT_TYPE_COMMAND_BUFFER_EXT;
		case VK_OBJECT_TYPE_FENCE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_FENCE_EXT;
		case VK_OBJECT_TYPE_DEVICE_MEMORY:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT;
		case VK_OBJECT_TYPE_BUFFER:
			return VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT;
		case VK_OBJECT_TYPE_IMAGE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_EXT;
		case VK_OBJECT_TYPE_EVENT:
			return VK_DEBUG_REPORT_OBJECT_TYPE_EVENT_EXT;
		case VK_OBJECT_TYPE_QUERY_POOL:
			return VK_DEBUG_REPORT_OBJECT_TYPE_QUERY_POOL_EXT;
		case VK_OBJECT_TYPE_BUFFER_VIEW:
			return VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_VIEW_EXT;
		case VK_OBJECT_TYPE_IMAGE_VIEW:
			return VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_VIEW_EXT;
		case VK_OBJECT_TYPE_SHADER_MODULE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SHADER_MODULE_EXT;
		case VK_OBJECT_TYPE_PIPELINE_CACHE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_PIPELINE_CACHE_EXT;
		case VK_OBJECT_TYPE_PIPELINE_LAYOUT:
			return VK_DEBUG_REPORT_OBJECT_TYPE_PIPELINE_LAYOUT_EXT;
		case VK_OBJECT_TYPE_RENDER_PASS:
			return VK_DEBUG_REPORT_OBJECT_TYPE_RENDER_PASS_EXT;
		case VK_OBJECT_TYPE_PIPELINE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_PIPELINE_EXT;
		case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT_EXT;
		case VK_OBJECT_TYPE_SAMPLER:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SAMPLER_EXT;
		case VK_OBJECT_TYPE_DESCRIPTOR_POOL:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DESCRIPTOR_POOL_EXT;
		case VK_OBJECT_TYPE_DESCRIPTOR_SET:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DESCRIPTOR_SET_EXT;
		case VK_OBJECT_TYPE_FRAMEBUFFER:
			return VK_DEBUG_REPORT_OBJECT_TYPE_FRAMEBUFFER_EXT;
		case VK_OBJECT_TYPE_COMMAND_POOL:
			return VK_DEBUG_REPORT_OBJECT_TYPE_COMMAND_POOL_EXT;
		case VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION_EXT;
		case VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_EXT;
		case VK_OBJECT_TYPE_SURFACE_KHR:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SURFACE_KHR_EXT;
		case VK_OBJECT_TYPE_SWAPCHAIN_KHR:
			return VK_DEBUG_REPORT_OBJECT_TYPE_SWAPCHAIN_KHR_EXT;
		case VK_OBJECT_TYPE_DISPLAY_KHR:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DISPLAY_KHR_EXT;
		case VK_OBJECT_TYPE_DISPLAY_MODE_KHR:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DISPLAY_MODE_KHR_EXT;
		case VK_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT:
			return VK_DEBUG_REPORT_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT_EXT;
		case VK_OBJECT_TYPE_CU_MODULE_NVX:
			return VK_DEBUG_REPORT_OBJECT_TYPE_CU_MODULE_NVX_EXT;
		case VK_OBJECT_TYPE_CU_FUNCTION_NVX:
			return VK_DEBUG_REPORT_OBJECT_TYPE_CU_FUNCTION_NVX_EXT;
		case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR:
			return VK_DEBUG_REPORT_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR_EXT;
		case VK_OBJECT_TYPE_VALIDATION_CACHE_EXT:
			return VK_DEBUG_REPORT_OBJECT_TYPE_VALIDATION_CACHE_EXT_EXT;
		case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_NV:
			return VK_DEBUG_REPORT_OBJECT_TYPE_ACCELERATION_STRUCTURE_NV_EXT;
		default:
			break;
	}

	return VK_DEBUG_REPORT_OBJECT_TYPE_UNKNOWN_EXT;
}

void RenderingDeviceDriverVulkan::_set_object_name(VkObjectType p_object_type, uint64_t p_object_handle, String p_object_name) {
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (functions.SetDebugUtilsObjectNameEXT != nullptr) {
		CharString obj_data = p_object_name.utf8();
		VkDebugUtilsObjectNameInfoEXT name_info;
		name_info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
		name_info.pNext = nullptr;
		name_info.objectType = p_object_type;
		name_info.objectHandle = p_object_handle;
		name_info.pObjectName = obj_data.get_data();
		functions.SetDebugUtilsObjectNameEXT(vk_device, &name_info);
	} else if (functions.DebugMarkerSetObjectNameEXT != nullptr) {
		// Debug marker extensions.
		CharString obj_data = p_object_name.utf8();
		VkDebugMarkerObjectNameInfoEXT name_info;
		name_info.sType = VK_STRUCTURE_TYPE_DEBUG_MARKER_OBJECT_NAME_INFO_EXT;
		name_info.pNext = nullptr;
		name_info.objectType = _convert_to_debug_report_objectType(p_object_type);
		name_info.object = p_object_handle;
		name_info.pObjectName = obj_data.get_data();
		functions.DebugMarkerSetObjectNameEXT(vk_device, &name_info);
	}
}

Error RenderingDeviceDriverVulkan::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	context_device = context_driver->device_get(p_device_index);
	physical_device = context_driver->physical_device_get(p_device_index);
	frame_count = p_frame_count;
	{
		const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
		debug_utils_enabled = (functions.CmdBeginDebugUtilsLabelEXT != nullptr || functions.CmdDebugMarkerBeginEXT != nullptr);
	}

	// Copy the queue family properties the context already retrieved.
	uint32_t queue_family_count = context_driver->queue_family_get_count(p_device_index);
	queue_family_properties.resize(queue_family_count);
	timestamp_valid_bits = 0;
	for (uint32_t i = 0; i < queue_family_count; i++) {
		queue_family_properties[i] = context_driver->queue_family_get(p_device_index, i);
		if ((queue_family_properties[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) &&
				queue_family_properties[i].timestampValidBits > 0) {
			if (timestamp_valid_bits == 0 || queue_family_properties[i].timestampValidBits < timestamp_valid_bits) {
				timestamp_valid_bits = queue_family_properties[i].timestampValidBits;
			}
		}
	}
	if (timestamp_valid_bits == 0 || timestamp_valid_bits > 64) {
		timestamp_valid_bits = 64;
	}

#if defined(SWAPPY_FRAME_PACING_ENABLED)
	swappy_frame_pacer_enable = GLOBAL_GET("display/window/frame_pacing/android/enable_frame_pacing");
	swappy_mode = GLOBAL_GET("display/window/frame_pacing/android/swappy_mode");

	if (VulkanHooks::get_singleton() != nullptr) {
		// Hooks control device creation & possibly presentation
		// (e.g. OpenXR) thus it's too risky to use Swappy.
		swappy_frame_pacer_enable = false;
		OS::get_singleton()->print("VulkanHooks detected (e.g. OpenXR): Force-disabling Swappy Frame Pacing.\n");
	}
#endif

	Error err = _initialize_device_extensions();
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan device extensions. This may be caused by an incompatible or outdated graphics driver.");

	_get_device_properties();

	err = _check_device_features();
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan device features. This may be caused by an incompatible or outdated graphics driver.");

	err = _check_device_capabilities();
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan device capabilities. This may be caused by an incompatible or outdated graphics driver.");

	LocalVector<VkDeviceQueueCreateInfo> queue_create_info;
	err = _add_queue_create_info(queue_create_info);
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan device queue. This may be caused by an incompatible or outdated graphics driver.");

	err = _initialize_device(queue_create_info);
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan device. This may be caused by an incompatible or outdated graphics driver.");

	err = _initialize_allocator();
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan memory allocator. This may be caused by an incompatible or outdated graphics driver.");

	err = _initialize_pipeline_cache();
	ERR_FAIL_COND_V_MSG(err != OK, err, "Couldn't initialize Vulkan pipeline cache. This may be caused by an incompatible or outdated graphics driver.");

	// Probe BDA transfer capability cheaply at init so RDG caches supports_compute_batch_transfers()
	// accurately; defer actual SPIR-V/compute pipeline creation until first batch transfer.
	_probe_bda_transfer_capability();

#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
	constexpr bool kIsMobileDescriptorPoolFloor = true;
#else
	constexpr bool kIsMobileDescriptorPoolFloor = false;
#endif
	max_descriptor_sets_per_pool = vulkan_resolve_max_descriptor_sets_per_pool(uint32_t(GLOBAL_GET("rendering/rendering_device/vulkan/max_descriptors_per_pool")), kIsMobileDescriptorPoolFloor);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	breadcrumb_buffer = buffer_create(2u * sizeof(uint32_t) * BREADCRUMB_BUFFER_ENTRIES, BufferUsageBits::BUFFER_USAGE_TRANSFER_TO_BIT, MemoryAllocationType::MEMORY_ALLOCATION_TYPE_CPU, UINT64_MAX);
#endif

	shader_container_format.set_debug_info_enabled(Engine::get_singleton()->is_generate_spirv_debug_info_enabled());

#if RECORD_PIPELINE_STATISTICS
	pipeline_statistics.file_access = FileAccess::open(RECORD_PIPELINE_STATISTICS_PATH, FileAccess::WRITE);
	ERR_FAIL_NULL_V_MSG(pipeline_statistics.file_access, ERR_CANT_CREATE, "Couldn't write Vulkan pipeline statistics file.");

	pipeline_statistics.file_access->store_csv_line({ "name", "hash", "stage", "spec", "glslang", "re-spirv", "time" });
	pipeline_statistics.file_access->flush();
#endif

	return OK;
}

/****************/
/**** MEMORY ****/
/****************/

static const uint32_t SMALL_ALLOCATION_MAX_SIZE = 4096;

VmaPool RenderingDeviceDriverVulkan::_find_or_create_small_allocs_pool(uint32_t p_mem_type_index) {
	if (small_allocs_pools.has(p_mem_type_index)) {
		return small_allocs_pools[p_mem_type_index];
	}

	print_verbose("Creating VMA small objects pool for memory type index " + itos(p_mem_type_index));

	VmaPoolCreateInfo pci = {};
	pci.memoryTypeIndex = p_mem_type_index;
	pci.flags = 0;
#ifdef ANDROID_ENABLED
	// Prevent small-object pools (<=4 KiB) from inheriting large-heap blockSize
	// on mobile UMA drivers (Mali GL mtrack bills full reserved VMA blocks), while
	// keeping 1 warm 1 MiB block across drain/restart.
	pci.blockSize = 1 * 1024 * 1024;
	pci.minBlockCount = 1;
#else
	pci.blockSize = 0;
	pci.minBlockCount = 0;
#endif
	pci.maxBlockCount = SIZE_MAX;
	pci.priority = 0.5f;
	pci.minAllocationAlignment = 0;
	pci.pMemoryAllocateNext = nullptr;
	VmaPool pool = VK_NULL_HANDLE;
	VkResult res = vmaCreatePool(allocator, &pci, &pool);
	small_allocs_pools[p_mem_type_index] = pool; // Don't try to create it again if failed the first time.
	ERR_FAIL_COND_V_MSG(res, pool, vformat("Couldn't create Vulkan memory allocator pool (VkResult error %d)", res));

	return pool;
}

/*****************/
/**** BUFFERS ****/
/*****************/

// RDD::BufferUsageBits == VkBufferUsageFlagBits.
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_TRANSFER_FROM_BIT, VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_TRANSFER_TO_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_TEXEL_BIT, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_UNIFORM_BIT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_STORAGE_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_INDEX_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_VERTEX_BIT, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_INDIRECT_BIT, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_SHADER_BINDING_TABLE_BIT, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR));

RDD::BufferID RenderingDeviceDriverVulkan::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	bool extra_tracking = Engine::get_singleton()->is_extra_gpu_memory_tracking_enabled();
#ifdef TESTS_ENABLED
	extra_tracking = extra_tracking || test_buffer_fault_stage;
	test_buffer_rollback_mask = 0;
	test_buffer_prefix = VK_NULL_HANDLE;
	test_buffer_allocation_prefix = nullptr;
#endif
	uint32_t alignment = 16u; // 16 bytes is reasonable.
	if (p_usage.has_flag(BUFFER_USAGE_UNIFORM_BIT)) {
		// Some GPUs (e.g. NVIDIA) have absurdly high alignments, like 256 bytes.
		alignment = MAX(alignment, physical_device_properties.limits.minUniformBufferOffsetAlignment);
	}
	if (p_usage.has_flag(BUFFER_USAGE_STORAGE_BIT)) {
		// This shouldn't be a problem since it's often <= 16 bytes. But do it just in case.
		alignment = MAX(alignment, physical_device_properties.limits.minStorageBufferOffsetAlignment);
	}
	// Align the size. This is specially important for BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT buffers.
	// For the rest, it should work thanks to VMA taking care of the details. But still align just in case.
	p_size = STEPIFY(p_size, alignment);

	const size_t original_size = p_size;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		p_size = p_size * frame_count;
	}
	VkBufferCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	create_info.size = p_size;
	create_info.usage = p_usage & ~BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT;
	const PFN_vkGetBufferDeviceAddress get_bda_fn = device_functions.GetBufferDeviceAddress;
	const bool has_bda_api = (physical_device_properties.apiVersion >= VK_API_VERSION_1_2) ||
			enabled_device_extension_names.has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
	const bool want_bda = buffer_device_address_support &&
			has_bda_api &&
			get_bda_fn != nullptr &&
			(p_usage.has_flag(BUFFER_USAGE_DEVICE_ADDRESS_BIT) ||
					(!p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT) &&
							(p_usage.has_flag(BUFFER_USAGE_STORAGE_BIT) ||
									p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT) ||
									p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT))));
	if (want_bda) {
		create_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	VmaMemoryUsage vma_usage = VMA_MEMORY_USAGE_UNKNOWN;
	uint32_t vma_flags_to_remove = 0;

	VmaAllocationCreateInfo alloc_create_info = {};
	const bool is_uma = (physical_device_properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
	switch (p_allocation_type) {
		case MEMORY_ALLOCATION_TYPE_CPU: {
			bool is_src = p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT);
			bool is_dst = p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT);
			if (is_src && !is_dst) {
				// Looks like a staging buffer: CPU maps, writes sequentially, then GPU copies to VRAM.
				alloc_create_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
				alloc_create_info.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
				if (!is_uma) {
					vma_flags_to_remove |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
				}
			}
			if (is_dst && !is_src) {
				// Looks like a readback buffer: GPU copies from VRAM, then CPU maps and reads.
				alloc_create_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
				alloc_create_info.preferredFlags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
				if (is_uma) {
					alloc_create_info.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
				} else {
					vma_flags_to_remove |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
				}
			}
			// On UMA GPUs (Adreno/Mali/iGPU), keep DEVICE_LOCAL preferred for sequential upload
			// buffers (e.g. FrameParamRing) instead of VMA_MEMORY_USAGE_AUTO_PREFER_HOST penalizing
			// DEVICE_LOCAL, and keep HOST_CACHED | DEVICE_LOCAL preferred for readback buffers
			// (e.g. StatusRing) while strictly requiring HOST_COHERENT_BIT | HOST_VISIBLE_BIT so
			// CPU reads remain 100% cache-coherent without manual invalidation.
			vma_usage = (is_uma && is_src && !is_dst) ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
			alloc_create_info.requiredFlags = (VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU: {
			vma_usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
			if (!extra_tracking) {
				// We must set it right now or else vmaFindMemoryTypeIndexForBufferInfo will use wrong parameters.
				alloc_create_info.usage = vma_usage;
			}
			if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
				alloc_create_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
			}
			alloc_create_info.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
			if (p_size <= SMALL_ALLOCATION_MAX_SIZE) {
				uint32_t mem_type_index = 0;
				vmaFindMemoryTypeIndexForBufferInfo(allocator, &create_info, &alloc_create_info, &mem_type_index);
				alloc_create_info.pool = _find_or_create_small_allocs_pool(mem_type_index);
			}
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE: {
			if (device_local_host_visible_host_coherent_memory_support) {
				vma_usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
				alloc_create_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
				alloc_create_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
			} else {
				ERR_FAIL_V_MSG(BufferID(), "GPU mappable buffers are unsupported on this device.");
			}
		} break;
	}

	VkBuffer vk_buffer = VK_NULL_HANDLE;
	VmaAllocation allocation = nullptr;
	VmaAllocationInfo alloc_info = {};
	auto rollback = [&]() {
		if (extra_tracking) {
			vkDestroyBuffer(vk_device, vk_buffer, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER));
#ifdef TESTS_ENABLED
			test_buffer_rollback_mask |= 1;
#endif
			if (allocation) {
				vmaFreeMemory(allocator, allocation);
#ifdef TESTS_ENABLED
				test_buffer_rollback_mask |= 2;
#endif
			}
		} else {
			vmaDestroyBuffer(allocator, vk_buffer, allocation);
		}
	};

	if (!extra_tracking) {
		alloc_create_info.preferredFlags &= ~vma_flags_to_remove;
		alloc_create_info.usage = vma_usage;
		VkResult err = vmaCreateBuffer(allocator, &create_info, &alloc_create_info, &vk_buffer, &allocation, &alloc_info);
		ERR_FAIL_COND_V_MSG(err, BufferID(), vformat("Can't create buffer of size: %d (VkResult error %d).", p_size, err));
	} else {
		VkResult err = vkCreateBuffer(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER), &vk_buffer);
		ERR_FAIL_COND_V_MSG(err, BufferID(), vformat("Can't create buffer of size: %d (VkResult error %d).", p_size, err));
#ifdef TESTS_ENABLED
		test_buffer_prefix = vk_buffer;
		err = test_buffer_fault_stage == 1 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vmaAllocateMemoryForBuffer(allocator, vk_buffer, &alloc_create_info, &allocation, &alloc_info);
		test_buffer_allocation_prefix = allocation;
#else
		err = vmaAllocateMemoryForBuffer(allocator, vk_buffer, &alloc_create_info, &allocation, &alloc_info);
#endif
		if (err != VK_SUCCESS) {
			rollback();
			ERR_FAIL_V_MSG(BufferID(), vformat("Can't allocate memory for buffer of size: %d (VkResult error %d).", p_size, err));
		}
#ifdef TESTS_ENABLED
		err = test_buffer_fault_stage == 2 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vmaBindBufferMemory2(allocator, allocation, 0, vk_buffer, nullptr);
#else
		err = vmaBindBufferMemory2(allocator, allocation, 0, vk_buffer, nullptr);
#endif
		if (err != VK_SUCCESS) {
			rollback();
			ERR_FAIL_V_MSG(BufferID(), vformat("Can't bind memory to buffer of size: %d (VkResult error %d).", p_size, err));
		}
	}

	// Bookkeep.
	BufferInfo *buf_info;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		void *persistent_ptr = nullptr;
		VkResult err = vmaMapMemory(allocator, allocation, &persistent_ptr);
		if (err != VK_SUCCESS) {
			rollback();
			ERR_FAIL_V_MSG(BufferID(), vformat("Couldn't map Vulkan buffer memory (VkResult error %d).", err));
		}

		BufferDynamicInfo *dyn_buffer = VersatileResource::allocate<BufferDynamicInfo>(resources_allocator);
		buf_info = dyn_buffer;
#ifdef DEBUG_ENABLED
		dyn_buffer->last_frame_mapped = p_frames_drawn - 1ul;
#endif
		dyn_buffer->frame_idx = 0u;
		dyn_buffer->persistent_ptr = (uint8_t *)persistent_ptr;
	} else {
		buf_info = VersatileResource::allocate<BufferInfo>(resources_allocator);
	}
	buf_info->vk_buffer = vk_buffer;
	buf_info->allocation.handle = allocation;
	buf_info->allocation.size = alloc_info.size;
	buf_info->size = original_size;
	buf_info->is_host_visible = (p_allocation_type == MEMORY_ALLOCATION_TYPE_CPU || p_allocation_type == MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE);
	if (want_bda && get_bda_fn != nullptr) {
		VkBufferDeviceAddressInfo addr_info = {};
		addr_info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		addr_info.buffer = vk_buffer;
		buf_info->device_address = get_bda_fn(vk_device, &addr_info);
		buf_info->has_device_address = (buf_info->device_address != 0);
		if (buf_info->has_device_address) {
			MutexLock lock(bda_address_map_mutex);
			bda_buffers_by_address.insert(buf_info->device_address, buf_info);
		}
	}

	return BufferID(buf_info);
}

bool RenderingDeviceDriverVulkan::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	ERR_FAIL_INDEX_V(p_format, DATA_FORMAT_MAX, false);
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL_V(buf_info, false);

	DEV_ASSERT(!buf_info->vk_view);

	VkBufferViewCreateInfo view_create_info = {};
	view_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
	view_create_info.buffer = buf_info->vk_buffer;
	view_create_info.format = RD_TO_VK_FORMAT[p_format];
	view_create_info.range = buf_info->allocation.size;

	VkResult res = vkCreateBufferView(vk_device, &view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER_VIEW), &buf_info->vk_view);
	ERR_FAIL_COND_V_MSG(res, false, vformat("Couldn't create Vulkan buffer view (VkResult error %d).", res));

	return true;
}

void RenderingDeviceDriverVulkan::buffer_free(BufferID p_buffer) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL(buf_info);
	if (buf_info->has_device_address) {
		MutexLock lock(bda_address_map_mutex);
		HashMap<uint64_t, BufferInfo *>::Iterator it = bda_buffers_by_address.find(buf_info->device_address);
		if (it && it->value == buf_info) {
			bda_buffers_by_address.remove(it);
		}
	}
	if (buf_info->vk_view) {
		vkDestroyBufferView(vk_device, buf_info->vk_view, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER_VIEW));
	}

	if (buf_info->is_dynamic()) {
		vmaUnmapMemory(allocator, buf_info->allocation.handle);
	} else {
		while (buf_info->map_count > 0) {
			vmaUnmapMemory(allocator, buf_info->allocation.handle);
			buf_info->map_count--;
		}
	}

	if (!Engine::get_singleton()->is_extra_gpu_memory_tracking_enabled()) {
		vmaDestroyBuffer(allocator, buf_info->vk_buffer, buf_info->allocation.handle);
	} else {
		vkDestroyBuffer(vk_device, buf_info->vk_buffer, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER));
		vmaFreeMemory(allocator, buf_info->allocation.handle);
	}

	if (buf_info->is_dynamic()) {
		VersatileResource::free(resources_allocator, (BufferDynamicInfo *)buf_info);
	} else {
		VersatileResource::free(resources_allocator, buf_info);
	}
}

uint64_t RenderingDeviceDriverVulkan::buffer_get_allocation_size(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL_V(buf_info, 0);
	return buf_info->allocation.size;
}

uint8_t *RenderingDeviceDriverVulkan::buffer_map(BufferID p_buffer) {
	int64_t native_code = 0;
	return buffer_map_observed(p_buffer, native_code);
}

uint8_t *RenderingDeviceDriverVulkan::buffer_map_observed(BufferID p_buffer, int64_t &r_native_code) {
	r_native_code = 0;
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL_V(buf_info, nullptr);
	ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), nullptr, "Buffer must NOT have BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT. Use buffer_persistent_map_advance() instead.");
	void *data_ptr = nullptr;
	VkResult err = vmaMapMemory(allocator, buf_info->allocation.handle, &data_ptr);
	r_native_code = static_cast<int64_t>(err);
	ERR_FAIL_COND_V_MSG(err, nullptr, vformat("Couldn't map buffer memory (VkResult error %d).", err));
	buf_info->map_count++;
	return (uint8_t *)data_ptr;
}

void RenderingDeviceDriverVulkan::buffer_unmap(BufferID p_buffer) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL(buf_info);
	if (buf_info->map_count > 0) {
		buf_info->map_count--;
	}
	vmaUnmapMemory(allocator, buf_info->allocation.handle);
}

uint8_t *RenderingDeviceDriverVulkan::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	BufferDynamicInfo *buf_info = (BufferDynamicInfo *)p_buffer.id;
	ERR_FAIL_NULL_V(buf_info, nullptr);
	ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), nullptr, "Buffer must have BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT. Use buffer_map() instead.");
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V_MSG(buf_info->last_frame_mapped == p_frames_drawn, nullptr, "Buffers with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT must only be mapped once per frame. Otherwise there could be race conditions with the GPU. Amalgamate all data uploading into one map(), use an extra buffer, or remove the bit.");
	buf_info->last_frame_mapped = p_frames_drawn;
#endif
	buf_info->frame_idx = (buf_info->frame_idx + 1u) % frame_count;
	return buf_info->persistent_ptr + buf_info->frame_idx * buf_info->size;
}

uint64_t RenderingDeviceDriverVulkan::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	uint64_t mask = 0u;
	uint64_t shift = 0u;

	for (const BufferID &buf : p_buffers) {
		const BufferInfo *buf_info = (const BufferInfo *)buf.id;
		ERR_FAIL_NULL_V(buf_info, 0);
		if (!buf_info->is_dynamic()) {
			continue;
		}
		mask |= buf_info->frame_idx << shift;
		// We can encode the frame index in 2 bits since frame_count won't be > 4.
		shift += 2UL;
	}

	return mask;
}

void RenderingDeviceDriverVulkan::buffer_flush(BufferID p_buffer) {
	BufferDynamicInfo *buf_info = (BufferDynamicInfo *)p_buffer.id;
	ERR_FAIL_NULL(buf_info);

	VkMemoryPropertyFlags mem_props_flags;
	vmaGetAllocationMemoryProperties(allocator, buf_info->allocation.handle, &mem_props_flags);

	const bool needs_flushing = !(mem_props_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

	if (needs_flushing) {
		if (buf_info->is_dynamic()) {
			pending_flushes.allocations.push_back(buf_info->allocation.handle);
			pending_flushes.offsets.push_back(buf_info->frame_idx * buf_info->size);
			pending_flushes.sizes.push_back(buf_info->size);
		} else {
			pending_flushes.allocations.push_back(buf_info->allocation.handle);
			pending_flushes.offsets.push_back(0u);
			pending_flushes.sizes.push_back(VK_WHOLE_SIZE);
		}
	}
}

uint64_t RenderingDeviceDriverVulkan::buffer_get_device_address(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	ERR_FAIL_NULL_V(buf_info, 0);
	if (!buf_info->has_device_address) {
		return 0;
	}
	return buf_info->device_address;
}

/*****************/
/**** TEXTURE ****/
/*****************/

static const VkImageType RD_TEX_TYPE_TO_VK_IMG_TYPE[RDD::TEXTURE_TYPE_MAX] = {
	VK_IMAGE_TYPE_1D,
	VK_IMAGE_TYPE_2D,
	VK_IMAGE_TYPE_3D,
	VK_IMAGE_TYPE_2D,
	VK_IMAGE_TYPE_1D,
	VK_IMAGE_TYPE_2D,
	VK_IMAGE_TYPE_2D,
};

static const VkSampleCountFlagBits RD_TO_VK_SAMPLE_COUNT[RDD::TEXTURE_SAMPLES_MAX] = {
	VK_SAMPLE_COUNT_1_BIT,
	VK_SAMPLE_COUNT_2_BIT,
	VK_SAMPLE_COUNT_4_BIT,
	VK_SAMPLE_COUNT_8_BIT,
	VK_SAMPLE_COUNT_16_BIT,
	VK_SAMPLE_COUNT_32_BIT,
	VK_SAMPLE_COUNT_64_BIT,
};

// RDD::TextureType == VkImageViewType.
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_1D_ARRAY));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_TYPE_CUBE_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY));

// RDD::TextureSwizzle == VkComponentSwizzle.
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_G, VK_COMPONENT_SWIZZLE_G));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_B, VK_COMPONENT_SWIZZLE_B));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_SWIZZLE_A, VK_COMPONENT_SWIZZLE_A));

// RDD::TextureAspectBits == VkImageAspectFlagBits.
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_DEPTH_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::TEXTURE_ASPECT_STENCIL_BIT, VK_IMAGE_ASPECT_STENCIL_BIT));

VkSampleCountFlagBits RenderingDeviceDriverVulkan::_ensure_supported_sample_count(TextureSamples p_requested_sample_count) {
	VkSampleCountFlags sample_count_flags = (physical_device_properties.limits.framebufferColorSampleCounts & physical_device_properties.limits.framebufferDepthSampleCounts);

	if ((sample_count_flags & RD_TO_VK_SAMPLE_COUNT[p_requested_sample_count])) {
		// The requested sample count is supported.
		return RD_TO_VK_SAMPLE_COUNT[p_requested_sample_count];
	} else {
		// Find the closest lower supported sample count.
		VkSampleCountFlagBits sample_count = RD_TO_VK_SAMPLE_COUNT[p_requested_sample_count];
		while (sample_count > VK_SAMPLE_COUNT_1_BIT) {
			if (sample_count_flags & sample_count) {
				return sample_count;
			}
			sample_count = (VkSampleCountFlagBits)(sample_count >> 1);
		}
	}
	return VK_SAMPLE_COUNT_1_BIT;
}

RDD::TextureSamples RenderingDeviceDriverVulkan::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	return TextureSamples(Math::get_shift_from_power_of_2((uint32_t)_ensure_supported_sample_count(p_format.samples)));
}

RDD::TextureID RenderingDeviceDriverVulkan::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	ERR_FAIL_INDEX_V(p_view.format, DATA_FORMAT_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_r, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_g, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_b, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_a, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_format.format, DATA_FORMAT_MAX, TextureID());
	for (const DataFormat shareable_format : p_format.shareable_formats) {
		ERR_FAIL_INDEX_V(shareable_format, DATA_FORMAT_MAX, TextureID());
	}
	ERR_FAIL_INDEX_V(p_format.samples, TEXTURE_SAMPLES_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_format.texture_type, TEXTURE_TYPE_MAX, TextureID());
	VkImageCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;

	if (p_format.shareable_formats.size()) {
		create_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

		if (enabled_device_extension_names.has(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) {
			VkFormat *vk_allowed_formats = ALLOCA_ARRAY(VkFormat, p_format.shareable_formats.size());
			for (int i = 0; i < p_format.shareable_formats.size(); i++) {
				vk_allowed_formats[i] = RD_TO_VK_FORMAT[p_format.shareable_formats[i]];
			}

			VkImageFormatListCreateInfoKHR *format_list_create_info = ALLOCA_SINGLE(VkImageFormatListCreateInfoKHR);
			*format_list_create_info = {};
			format_list_create_info->sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR;
			format_list_create_info->viewFormatCount = p_format.shareable_formats.size();
			format_list_create_info->pViewFormats = vk_allowed_formats;

			create_info.pNext = format_list_create_info;
		}
	}

	if (p_format.texture_type == TEXTURE_TYPE_CUBE || p_format.texture_type == TEXTURE_TYPE_CUBE_ARRAY) {
		create_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	}
	/*if (p_format.texture_type == TEXTURE_TYPE_2D || p_format.texture_type == TEXTURE_TYPE_2D_ARRAY) {
		create_info.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
	}*/

	bool use_subsampled_images = VulkanHooks::get_singleton() && VulkanHooks::get_singleton()->use_subsampled_images();
	if (fdm_capabilities.attachment_supported && use_subsampled_images && p_format.is_subsampled && (p_format.usage_bits & (TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT))) {
		create_info.flags |= VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT;
	}

	if (fdm_capabilities.offset_supported && (p_format.usage_bits & (TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT | TEXTURE_USAGE_VRS_ATTACHMENT_BIT))) {
		create_info.flags |= VK_IMAGE_CREATE_FRAGMENT_DENSITY_MAP_OFFSET_BIT_QCOM;
	}

	create_info.imageType = RD_TEX_TYPE_TO_VK_IMG_TYPE[p_format.texture_type];

	create_info.format = RD_TO_VK_FORMAT[p_format.format];

	create_info.extent.width = p_format.width;
	create_info.extent.height = p_format.height;
	create_info.extent.depth = p_format.depth;

	create_info.mipLevels = p_format.mipmaps;
	create_info.arrayLayers = p_format.array_layers;

	ERR_FAIL_COND_V_MSG(texture_get_nearest_supported_samples(p_format) != p_format.samples, TextureID(), "Unsupported sample count.");
	create_info.samples = RD_TO_VK_SAMPLE_COUNT[p_format.samples];
	create_info.tiling = (p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;

	// Usage.
	if ((p_format.usage_bits & TEXTURE_USAGE_SAMPLING_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_COLOR_ATTACHMENT_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	if ((p_format.usage_bits & (TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT))) {
		create_info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_INPUT_ATTACHMENT_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_VRS_ATTACHMENT_BIT) && (p_format.usage_bits & TEXTURE_USAGE_VRS_FRAGMENT_SHADING_RATE_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_VRS_ATTACHMENT_BIT) && (p_format.usage_bits & TEXTURE_USAGE_VRS_FRAGMENT_DENSITY_MAP_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_CAN_UPDATE_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_FROM_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_TO_BIT)) {
		create_info.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}

	create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	// Allocate memory.

	uint32_t width = 0, height = 0;
	uint32_t image_size = get_image_format_required_size(p_format.format, p_format.width, p_format.height, p_format.depth, p_format.mipmaps, &width, &height);

	VmaAllocationCreateInfo alloc_create_info = {};
	alloc_create_info.flags = (p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : 0;

	// Probe the actual transient image. Some devices expose lazy heaps which are
	// incompatible with a particular format or sample count. Keep the original
	// usage intact on fallback, including any sampling, transfer or storage bits.
	constexpr VkImageUsageFlags attachments = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
	if ((p_format.usage_bits & TEXTURE_USAGE_TRANSIENT_BIT) && !(p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) &&
			(create_info.usage & attachments) && !(create_info.usage & ~attachments)) {
		VmaAllocationCreateInfo lazy = {};
		lazy.usage = VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED;
		lazy.requiredFlags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
		create_info.usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
		uint32_t memory_type_index = 0;
		if (vmaFindMemoryTypeIndexForImageInfo(allocator, &create_info, &lazy, &memory_type_index) == VK_SUCCESS) {
			alloc_create_info = lazy;
		} else {
			create_info.usage &= ~VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
		}
	}

	// Lazy allocations imply DEDICATED_MEMORY_BIT and cannot use our small pools.
	if (alloc_create_info.usage != VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED) {
		alloc_create_info.preferredFlags = (p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		if (image_size <= SMALL_ALLOCATION_MAX_SIZE) {
			uint32_t mem_type_index = 0;
			if (vmaFindMemoryTypeIndexForImageInfo(allocator, &create_info, &alloc_create_info, &mem_type_index) == VK_SUCCESS) {
				alloc_create_info.pool = _find_or_create_small_allocs_pool(mem_type_index);
			}
		}
	}

	// Create.

	VkImage vk_image = VK_NULL_HANDLE;
	VmaAllocation allocation = nullptr;
	VmaAllocationInfo alloc_info = {};

	bool extra_tracking = Engine::get_singleton()->is_extra_gpu_memory_tracking_enabled();
#ifdef TESTS_ENABLED
	extra_tracking = extra_tracking || test_texture_fault_stage;
	test_texture_rollback_mask = 0;
	test_texture_prefix = VK_NULL_HANDLE;
	test_texture_allocation_prefix = nullptr;
#endif
	auto rollback = [&]() {
		if (extra_tracking) {
			if (vk_image) {
				vkDestroyImage(vk_device, vk_image, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE));
#ifdef TESTS_ENABLED
				test_texture_rollback_mask |= 1;
#endif
			}
			if (allocation) {
				vmaFreeMemory(allocator, allocation);
#ifdef TESTS_ENABLED
				test_texture_rollback_mask |= 2;
#endif
			}
		} else {
			vmaDestroyImage(allocator, vk_image, allocation);
		}
	};

	if (!extra_tracking) {
		if (alloc_create_info.usage == VMA_MEMORY_USAGE_UNKNOWN) {
			alloc_create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		}
		VkResult err = vmaCreateImage(allocator, &create_info, &alloc_create_info, &vk_image, &allocation, &alloc_info);
		ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image in memory for use with extra GPU memory tracking (VkResult error %d).", err));
	} else {
		VkResult err = vkCreateImage(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE), &vk_image);
		ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image (VkResult error %d).", err));
#ifdef TESTS_ENABLED
		test_texture_prefix = vk_image;
		err = test_texture_fault_stage == 1 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vmaAllocateMemoryForImage(allocator, vk_image, &alloc_create_info, &allocation, &alloc_info);
		test_texture_allocation_prefix = allocation;
#else
		err = vmaAllocateMemoryForImage(allocator, vk_image, &alloc_create_info, &allocation, &alloc_info);
#endif
		if (err != VK_SUCCESS) {
			rollback();
			ERR_FAIL_V_MSG(TextureID(), vformat("Couldn't allocate memory for Vulkan image (VkResult error %d).", err));
		}
#ifdef TESTS_ENABLED
		err = test_texture_fault_stage == 2 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vmaBindImageMemory2(allocator, allocation, 0, vk_image, nullptr);
#else
		err = vmaBindImageMemory2(allocator, allocation, 0, vk_image, nullptr);
#endif
		if (err != VK_SUCCESS) {
			rollback();
			ERR_FAIL_V_MSG(TextureID(), vformat("Couldn't bind memory to Vulkan image (VkResult error %d).", err));
		}
	}

	// Create view.

	VkImageViewCreateInfo image_view_create_info = {};
	image_view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	image_view_create_info.image = vk_image;
	image_view_create_info.viewType = (VkImageViewType)p_format.texture_type;
	image_view_create_info.format = RD_TO_VK_FORMAT[p_view.format];
	image_view_create_info.components.r = (VkComponentSwizzle)p_view.swizzle_r;
	image_view_create_info.components.g = (VkComponentSwizzle)p_view.swizzle_g;
	image_view_create_info.components.b = (VkComponentSwizzle)p_view.swizzle_b;
	image_view_create_info.components.a = (VkComponentSwizzle)p_view.swizzle_a;
	image_view_create_info.subresourceRange.levelCount = create_info.mipLevels;
	image_view_create_info.subresourceRange.layerCount = create_info.arrayLayers;
	if ((p_format.usage_bits & (TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT))) {
		image_view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	} else {
		image_view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	}

	VkImageViewASTCDecodeModeEXT decode_mode;
	if (enabled_device_extension_names.has(VK_EXT_ASTC_DECODE_MODE_EXTENSION_NAME)) {
		if (image_view_create_info.format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && image_view_create_info.format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
			decode_mode.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT;
			decode_mode.pNext = nullptr;
			decode_mode.decodeMode = VK_FORMAT_R8G8B8A8_UNORM;
			image_view_create_info.pNext = &decode_mode;
		}
	}

	VkImageView vk_image_view = VK_NULL_HANDLE;
	VkResult err;
#ifdef TESTS_ENABLED
	err = test_texture_fault_stage == 3 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &vk_image_view);
#else
	err = vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &vk_image_view);
#endif
	if (err) {
		rollback();

		ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image view (VkResult error %d).", err));
	}

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->vk_image = vk_image;
	tex_info->vk_view = vk_image_view;
	tex_info->rd_format = p_format.format;
	tex_info->vk_create_info = create_info;
	tex_info->vk_view_create_info = image_view_create_info;
	tex_info->allocation.handle = allocation;
	tex_info->is_subsampled = (create_info.flags & VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT) != 0;
#ifdef DEBUG_ENABLED
	tex_info->transient = (create_info.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0;
#endif
	vmaGetAllocationInfo(allocator, tex_info->allocation.handle, &tex_info->allocation.info);

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCreateImageView: 0x%uX for 0x%uX", uint64_t(vk_image_view), uint64_t(vk_image)));
#endif

	return TextureID(tex_info);
}

void RenderingDeviceDriverVulkan::_fill_aliased_image_create_info(const TextureFormat &p_format, VkImageCreateInfo &r_create_info) {
	r_create_info = {};
	r_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	r_create_info.flags = VK_IMAGE_CREATE_ALIAS_BIT;
	if (p_format.texture_type == TEXTURE_TYPE_CUBE || p_format.texture_type == TEXTURE_TYPE_CUBE_ARRAY) {
		r_create_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	}
	r_create_info.imageType = RD_TEX_TYPE_TO_VK_IMG_TYPE[p_format.texture_type];
	r_create_info.format = RD_TO_VK_FORMAT[p_format.format];
	r_create_info.extent.width = p_format.width;
	r_create_info.extent.height = p_format.height;
	r_create_info.extent.depth = p_format.depth;
	r_create_info.mipLevels = p_format.mipmaps;
	r_create_info.arrayLayers = p_format.array_layers;
	r_create_info.samples = _ensure_supported_sample_count(p_format.samples);
	r_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
	if (p_format.usage_bits & TEXTURE_USAGE_SAMPLING_BIT) {
		r_create_info.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) {
		r_create_info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_COLOR_ATTACHMENT_BIT) {
		r_create_info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	if (p_format.usage_bits & (TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT)) {
		r_create_info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_INPUT_ATTACHMENT_BIT) {
		r_create_info.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
	}
	if (p_format.usage_bits & (TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT)) {
		r_create_info.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_FROM_BIT) {
		r_create_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}
	r_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	r_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool RenderingDeviceDriverVulkan::texture_get_aliasing_requirements(const TextureFormat &p_format, uint64_t &r_size, uint64_t &r_alignment, uint32_t &r_memory_type_bits) {
	if (physical_device_properties.apiVersion < VK_API_VERSION_1_1) {
		return false;
	}
	if (!p_format.shareable_formats.is_empty() || (p_format.usage_bits & (TEXTURE_USAGE_CPU_READ_BIT | TEXTURE_USAGE_TRANSIENT_BIT)) || p_format.is_subsampled) {
		return false;
	}
	VkImageCreateInfo create_info;
	_fill_aliased_image_create_info(p_format, create_info);
	VkImage tmp_image = VK_NULL_HANDLE;
	if (vkCreateImage(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE), &tmp_image) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements mem_req = {};
	vkGetImageMemoryRequirements(vk_device, tmp_image, &mem_req);
	vkDestroyImage(vk_device, tmp_image, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE));
	if (mem_req.size == 0 || mem_req.memoryTypeBits == 0) {
		return false;
	}
	r_size = mem_req.size;
	r_alignment = MAX(uint64_t(mem_req.alignment), uint64_t(1));
	r_memory_type_bits = mem_req.memoryTypeBits;
	return true;
}

RDD::AliasingPoolID RenderingDeviceDriverVulkan::aliasing_pool_create(uint64_t p_size, uint32_t p_memory_type_bits) {
	if (p_size == 0 || p_memory_type_bits == 0) {
		return AliasingPoolID();
	}
	VkMemoryRequirements mem_req = {};
	mem_req.size = p_size;
	mem_req.alignment = 65536;
	mem_req.memoryTypeBits = p_memory_type_bits;

	VmaAllocationCreateInfo alloc_ci = {};
	alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	alloc_ci.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	VmaAllocation allocation = nullptr;
	VmaAllocationInfo alloc_info = {};
	VkResult err = vmaAllocateMemory(allocator, &mem_req, &alloc_ci, &allocation, &alloc_info);
	if (err != VK_SUCCESS || allocation == nullptr) {
		return AliasingPoolID();
	}

	AliasingPoolInfo *pool_info = memnew(AliasingPoolInfo);
	pool_info->allocation = allocation;
	pool_info->size = alloc_info.size;
	return AliasingPoolID(pool_info);
}

void RenderingDeviceDriverVulkan::aliasing_pool_free(AliasingPoolID p_pool) {
	AliasingPoolInfo *pool_info = (AliasingPoolInfo *)p_pool.id;
	if (!pool_info) {
		return;
	}
	if (pool_info->allocation) {
		vmaFreeMemory(allocator, pool_info->allocation);
	}
	memdelete(pool_info);
}

uint64_t RenderingDeviceDriverVulkan::aliasing_pool_get_size(AliasingPoolID p_pool) {
	const AliasingPoolInfo *pool_info = (const AliasingPoolInfo *)p_pool.id;
	return pool_info ? pool_info->size : 0;
}

RDD::TextureID RenderingDeviceDriverVulkan::texture_create_aliased(const TextureFormat &p_format, const TextureView &p_view, AliasingPoolID p_pool, uint64_t p_offset) {
	const AliasingPoolInfo *pool_info = (const AliasingPoolInfo *)p_pool.id;
	if (!pool_info || !pool_info->allocation) {
		return TextureID();
	}
	VkImageCreateInfo create_info;
	_fill_aliased_image_create_info(p_format, create_info);

	VkImage vk_image = VK_NULL_HANDLE;
	VkResult err = vmaCreateAliasingImage2(allocator, pool_info->allocation, p_offset, &create_info, &vk_image);
	if (err != VK_SUCCESS || vk_image == VK_NULL_HANDLE) {
		return TextureID();
	}

	VkImageViewCreateInfo image_view_create_info = {};
	image_view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	image_view_create_info.image = vk_image;
	image_view_create_info.viewType = (VkImageViewType)p_format.texture_type;
	image_view_create_info.format = RD_TO_VK_FORMAT[p_view.format];
	image_view_create_info.components.r = (VkComponentSwizzle)p_view.swizzle_r;
	image_view_create_info.components.g = (VkComponentSwizzle)p_view.swizzle_g;
	image_view_create_info.components.b = (VkComponentSwizzle)p_view.swizzle_b;
	image_view_create_info.components.a = (VkComponentSwizzle)p_view.swizzle_a;
	image_view_create_info.subresourceRange.levelCount = create_info.mipLevels;
	image_view_create_info.subresourceRange.layerCount = create_info.arrayLayers;
	if ((p_format.usage_bits & (TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT))) {
		image_view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	} else {
		image_view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	}

	VkImageView vk_image_view = VK_NULL_HANDLE;
	err = vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &vk_image_view);
	if (err != VK_SUCCESS) {
		vkDestroyImage(vk_device, vk_image, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE));
		return TextureID();
	}

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->vk_image = vk_image;
	tex_info->vk_view = vk_image_view;
	tex_info->rd_format = p_format.format;
	tex_info->vk_create_info = create_info;
	tex_info->vk_view_create_info = image_view_create_info;
	tex_info->allocation = {};
	tex_info->is_aliased = true;
	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverVulkan::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	ERR_FAIL_INDEX_V(p_format, DATA_FORMAT_MAX, TextureID());
	VkImage vk_image = (VkImage)p_native_texture;

	// We only need to create a view into the already existing natively-provided texture.

	VkImageViewCreateInfo image_view_create_info = {};
	image_view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	image_view_create_info.image = vk_image;
	image_view_create_info.viewType = (VkImageViewType)p_type;
	image_view_create_info.format = RD_TO_VK_FORMAT[p_format];
	image_view_create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	image_view_create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	image_view_create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	image_view_create_info.components.a = VK_COMPONENT_SWIZZLE_A;
	image_view_create_info.subresourceRange.baseMipLevel = 0;
	image_view_create_info.subresourceRange.levelCount = p_mipmaps;
	image_view_create_info.subresourceRange.layerCount = p_array_layers;
	image_view_create_info.subresourceRange.aspectMask = p_depth_stencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;

	VkImageView vk_image_view = VK_NULL_HANDLE;
	VkResult err = vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &vk_image_view);
	if (err) {
		ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image view for extension texture (VkResult error %d).", err));
	}

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->vk_view = vk_image_view;
	tex_info->rd_format = p_format;
	tex_info->vk_view_create_info = image_view_create_info;
#ifdef DEBUG_ENABLED
	tex_info->created_from_extension = true;
#endif
	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverVulkan::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	ERR_FAIL_INDEX_V(p_view.format, DATA_FORMAT_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_r, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_g, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_b, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_a, TEXTURE_SWIZZLE_MAX, TextureID());
	const TextureInfo *owner_tex_info = (const TextureInfo *)p_original_texture.id;
	ERR_FAIL_NULL_V(owner_tex_info, TextureID());
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V(!owner_tex_info->allocation.handle && !owner_tex_info->created_from_extension && !owner_tex_info->is_aliased, TextureID());
#endif
	VkImageViewCreateInfo image_view_create_info = owner_tex_info->vk_view_create_info;
	image_view_create_info.format = RD_TO_VK_FORMAT[p_view.format];
	image_view_create_info.components.r = (VkComponentSwizzle)p_view.swizzle_r;
	image_view_create_info.components.g = (VkComponentSwizzle)p_view.swizzle_g;
	image_view_create_info.components.b = (VkComponentSwizzle)p_view.swizzle_b;
	image_view_create_info.components.a = (VkComponentSwizzle)p_view.swizzle_a;

	if (enabled_device_extension_names.has(VK_KHR_MAINTENANCE_2_EXTENSION_NAME)) {
		// May need to make VK_KHR_maintenance2 mandatory and thus has Vulkan 1.1 be our minimum supported version
		// if we require setting this information. Vulkan 1.0 may simply not care.
		if (image_view_create_info.format != owner_tex_info->vk_view_create_info.format) {
			VkImageViewUsageCreateInfo *usage_info = ALLOCA_SINGLE(VkImageViewUsageCreateInfo);
			*usage_info = {};
			usage_info->sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
			usage_info->usage = owner_tex_info->vk_create_info.usage;

			// Certain features may not be available for the format of the view.
			{
				VkFormatProperties properties = {};
				vkGetPhysicalDeviceFormatProperties(physical_device, RD_TO_VK_FORMAT[p_view.format], &properties);
				const VkFormatFeatureFlags &supported_flags = owner_tex_info->vk_create_info.tiling == VK_IMAGE_TILING_LINEAR ? properties.linearTilingFeatures : properties.optimalTilingFeatures;
				if ((usage_info->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !(supported_flags & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
					usage_info->usage &= ~uint32_t(VK_IMAGE_USAGE_STORAGE_BIT);
				}
				if ((usage_info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(supported_flags & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
					usage_info->usage &= ~uint32_t(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
				}
			}

			image_view_create_info.pNext = usage_info;
		}
	}

	VkImageView new_vk_image_view = VK_NULL_HANDLE;
	VkResult err = vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &new_vk_image_view);
	ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image view for shared texture (VkResult error %d).", err));

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	*tex_info = *owner_tex_info;
	tex_info->vk_view = new_vk_image_view;
	tex_info->vk_view_create_info = image_view_create_info;
	tex_info->allocation = {};
	tex_info->is_aliased = false;

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCreateImageView: 0x%uX for 0x%uX", uint64_t(new_vk_image_view), uint64_t(owner_tex_info->vk_view_create_info.image)));
#endif

	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverVulkan::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	ERR_FAIL_INDEX_V(p_view.format, DATA_FORMAT_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_r, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_g, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_b, TEXTURE_SWIZZLE_MAX, TextureID());
	ERR_FAIL_INDEX_V(p_view.swizzle_a, TEXTURE_SWIZZLE_MAX, TextureID());
	const TextureInfo *owner_tex_info = (const TextureInfo *)p_original_texture.id;
	ERR_FAIL_NULL_V(owner_tex_info, TextureID());
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V(!owner_tex_info->allocation.handle && !owner_tex_info->created_from_extension && !owner_tex_info->is_aliased, TextureID());
#endif

	VkImageViewCreateInfo image_view_create_info = owner_tex_info->vk_view_create_info;
	switch (p_slice_type) {
		case TEXTURE_SLICE_2D: {
			image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
		} break;
		case TEXTURE_SLICE_3D: {
			image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
		} break;
		case TEXTURE_SLICE_CUBEMAP: {
			image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
		} break;
		case TEXTURE_SLICE_2D_ARRAY: {
			image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		} break;
		default: {
			return TextureID(nullptr);
		}
	}
	image_view_create_info.format = RD_TO_VK_FORMAT[p_view.format];
	image_view_create_info.components.r = (VkComponentSwizzle)p_view.swizzle_r;
	image_view_create_info.components.g = (VkComponentSwizzle)p_view.swizzle_g;
	image_view_create_info.components.b = (VkComponentSwizzle)p_view.swizzle_b;
	image_view_create_info.components.a = (VkComponentSwizzle)p_view.swizzle_a;
	image_view_create_info.subresourceRange.baseMipLevel = p_mipmap;
	image_view_create_info.subresourceRange.levelCount = p_mipmaps;
	image_view_create_info.subresourceRange.baseArrayLayer = p_layer;
	image_view_create_info.subresourceRange.layerCount = p_layers;

	VkImageView new_vk_image_view = VK_NULL_HANDLE;
	VkResult err = vkCreateImageView(vk_device, &image_view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &new_vk_image_view);
	ERR_FAIL_COND_V_MSG(err, TextureID(), vformat("Couldn't create Vulkan image view for shared texture from slice (VkResult error %d).", err));

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	*tex_info = *owner_tex_info;
	tex_info->vk_view = new_vk_image_view;
	tex_info->vk_view_create_info = image_view_create_info;
	tex_info->allocation = {};
	tex_info->is_aliased = false;

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCreateImageView: 0x%uX for 0x%uX (%d %d %d %d)", uint64_t(new_vk_image_view), uint64_t(owner_tex_info->vk_view_create_info.image), p_mipmap, p_mipmaps, p_layer, p_layers));
#endif

	return TextureID(tex_info);
}

void RenderingDeviceDriverVulkan::texture_free(TextureID p_texture) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	ERR_FAIL_NULL(tex_info);
	vkDestroyImageView(vk_device, tex_info->vk_view, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW));
	if (tex_info->is_aliased) {
		if (tex_info->vk_image != VK_NULL_HANDLE) {
			vkDestroyImage(vk_device, tex_info->vk_image, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE));
		}
	} else if (tex_info->allocation.handle) {
		if (!Engine::get_singleton()->is_extra_gpu_memory_tracking_enabled()) {
			vmaDestroyImage(allocator, tex_info->vk_view_create_info.image, tex_info->allocation.handle);
		} else {
			vkDestroyImage(vk_device, tex_info->vk_image, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_BUFFER));
			vmaFreeMemory(allocator, tex_info->allocation.handle);
		}
	}
	VersatileResource::free(resources_allocator, tex_info);
}

uint64_t RenderingDeviceDriverVulkan::texture_get_allocation_size(TextureID p_texture) {
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
	ERR_FAIL_NULL_V(tex_info, 0);
	return tex_info->allocation.info.size;
}

void RenderingDeviceDriverVulkan::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	ERR_FAIL_COND(!r_layout);
	*r_layout = {};
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
	ERR_FAIL_NULL(tex_info);

	uint32_t w = MAX(1u, tex_info->vk_create_info.extent.width >> p_subresource.mipmap);
	uint32_t h = MAX(1u, tex_info->vk_create_info.extent.height >> p_subresource.mipmap);
	uint32_t d = MAX(1u, tex_info->vk_create_info.extent.depth >> p_subresource.mipmap);

	uint32_t bw = 0, bh = 0;
	get_compressed_image_format_block_dimensions(tex_info->rd_format, bw, bh);

	uint32_t sbw = 0, sbh = 0;
	r_layout->size = get_image_format_required_size(tex_info->rd_format, w, h, d, 1, &sbw, &sbh);
	r_layout->row_pitch = r_layout->size / ((sbh / bh) * d);
}

Vector<uint8_t> RenderingDeviceDriverVulkan::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	const TextureInfo *tex = (const TextureInfo *)p_texture.id;
	ERR_FAIL_NULL_V(tex, Vector<uint8_t>());

	DataFormat tex_format = tex->rd_format;
	uint32_t tex_width = tex->vk_create_info.extent.width;
	uint32_t tex_height = tex->vk_create_info.extent.height;
	uint32_t tex_depth = tex->vk_create_info.extent.depth;
	uint32_t tex_mipmaps = tex->vk_create_info.mipLevels;

	uint32_t width, height, depth;
	uint32_t tight_mip_size = get_image_format_required_size(tex_format, tex_width, tex_height, tex_depth, tex_mipmaps, &width, &height, &depth);

	Vector<uint8_t> image_data;
	image_data.resize(tight_mip_size);

	uint32_t blockw, blockh;
	get_compressed_image_format_block_dimensions(tex_format, blockw, blockh);
	uint32_t block_size = get_compressed_image_format_block_byte_size(tex_format);
	uint32_t pixel_size = get_image_format_pixel_size(tex_format);

	void *data_ptr = nullptr;
	VkResult err = vmaMapMemory(allocator, tex->allocation.handle, &data_ptr);
	ERR_FAIL_COND_V_MSG(err, Vector<uint8_t>(), vformat("Couldn't map Vulkan memory for texture (VkResult error %d).", err));

	{
		uint8_t *w = image_data.ptrw();

		uint32_t mipmap_offset = 0;
		for (uint32_t mm_i = 0; mm_i < tex_mipmaps; mm_i++) {
			uint32_t image_total = get_image_format_required_size(tex_format, tex_width, tex_height, tex_depth, mm_i + 1, &width, &height, &depth);

			uint8_t *write_ptr_mipmap = w + mipmap_offset;
			tight_mip_size = image_total - mipmap_offset;

			VkImageSubresource vk_subres = {};
			vk_subres.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			vk_subres.arrayLayer = p_layer;
			vk_subres.mipLevel = mm_i;

			VkSubresourceLayout vk_layout = {};
			vkGetImageSubresourceLayout(vk_device, tex->vk_view_create_info.image, &vk_subres, &vk_layout);

			for (uint32_t z = 0; z < depth; z++) {
				uint8_t *write_ptr = write_ptr_mipmap + z * tight_mip_size / depth;
				const uint8_t *slice_read_ptr = (uint8_t *)data_ptr + vk_layout.offset + z * vk_layout.depthPitch;

				if (block_size > 1) {
					// Compressed.
					uint32_t line_width = (block_size * (width / blockw));
					for (uint32_t y = 0; y < height / blockh; y++) {
						const uint8_t *rptr = slice_read_ptr + y * vk_layout.rowPitch;
						uint8_t *wptr = write_ptr + y * line_width;

						memcpy(wptr, rptr, line_width);
					}
				} else {
					// Uncompressed.
					for (uint32_t y = 0; y < height; y++) {
						const uint8_t *rptr = slice_read_ptr + y * vk_layout.rowPitch;
						uint8_t *wptr = write_ptr + y * pixel_size * width;
						memcpy(wptr, rptr, (uint64_t)pixel_size * width);
					}
				}
			}

			mipmap_offset = image_total;
		}
	}

	vmaUnmapMemory(allocator, tex->allocation.handle);

	return image_data;
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverVulkan::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	ERR_FAIL_INDEX_V(p_format, DATA_FORMAT_MAX, 0);
	if (p_format >= DATA_FORMAT_ASTC_4x4_SFLOAT_BLOCK && p_format <= DATA_FORMAT_ASTC_12x12_SFLOAT_BLOCK && !enabled_device_extension_names.has(VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME)) {
		// Formats that were introduced later with extensions must not reach vkGetPhysicalDeviceFormatProperties if the extension isn't available. This means it's not supported.
		return 0;
	}
	VkFormatProperties properties = {};
	vkGetPhysicalDeviceFormatProperties(physical_device, RD_TO_VK_FORMAT[p_format], &properties);

	const VkFormatFeatureFlags &flags = p_cpu_readable ? properties.linearTilingFeatures : properties.optimalTilingFeatures;

	// Everything supported by default makes an all-or-nothing check easier for the caller.
	BitField<RDD::TextureUsageBits> supported = INT64_MAX;

	if (!(flags & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
		supported.clear_flag(TEXTURE_USAGE_SAMPLING_BIT);
	}
	if (!(flags & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
		supported.clear_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	}
	if (!(flags & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		supported.clear_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		supported.clear_flag(TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT);
	}
	if (!(flags & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
		supported.clear_flag(TEXTURE_USAGE_STORAGE_BIT);
	}
	if (!(flags & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT)) {
		supported.clear_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
	}
	if (p_format != DATA_FORMAT_R8_UINT && p_format != DATA_FORMAT_R8G8_UNORM) {
		supported.clear_flag(TEXTURE_USAGE_VRS_ATTACHMENT_BIT);
	}

	return supported;
}

bool RenderingDeviceDriverVulkan::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	ERR_FAIL_INDEX_V(p_format, DATA_FORMAT_MAX, false);
	return true;
}

/*****************/
/**** SAMPLER ****/
/*****************/

// RDD::SamplerRepeatMode == VkSamplerAddressMode.
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_REPEAT_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_REPEAT_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_REPEAT_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_REPEAT_MODE_MIRROR_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE));

// RDD::SamplerBorderColor == VkBorderColor.
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_INT_TRANSPARENT_BLACK, VK_BORDER_COLOR_INT_TRANSPARENT_BLACK));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_INT_OPAQUE_BLACK, VK_BORDER_COLOR_INT_OPAQUE_BLACK));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_WHITE, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::SAMPLER_BORDER_COLOR_INT_OPAQUE_WHITE, VK_BORDER_COLOR_INT_OPAQUE_WHITE));

static uint32_t _sampler_filter_value(const RDD::SamplerFilter *p_filter) {
	static_assert(sizeof(RDD::SamplerFilter) == sizeof(uint32_t));
	uint32_t value = 0;
	memcpy(&value, p_filter, sizeof(value));
	return value;
}

RDD::SamplerID RenderingDeviceDriverVulkan::sampler_create(const SamplerState &p_state) {
	const uint32_t mag_filter = _sampler_filter_value(&p_state.mag_filter);
	const uint32_t min_filter = _sampler_filter_value(&p_state.min_filter);
	const uint32_t mip_filter = _sampler_filter_value(&p_state.mip_filter);
	ERR_FAIL_COND_V(mag_filter > SAMPLER_FILTER_LINEAR, SamplerID());
	ERR_FAIL_COND_V(min_filter > SAMPLER_FILTER_LINEAR, SamplerID());
	ERR_FAIL_COND_V(mip_filter > SAMPLER_FILTER_LINEAR, SamplerID());
	ERR_FAIL_INDEX_V(p_state.repeat_u, SAMPLER_REPEAT_MODE_MAX, SamplerID());
	ERR_FAIL_INDEX_V(p_state.repeat_v, SAMPLER_REPEAT_MODE_MAX, SamplerID());
	ERR_FAIL_INDEX_V(p_state.repeat_w, SAMPLER_REPEAT_MODE_MAX, SamplerID());
	ERR_FAIL_INDEX_V(p_state.compare_op, COMPARE_OP_MAX, SamplerID());
	ERR_FAIL_INDEX_V(p_state.border_color, SAMPLER_BORDER_COLOR_MAX, SamplerID());
	VkSamplerCreateInfo sampler_create_info = {};
	sampler_create_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sampler_create_info.pNext = nullptr;
	sampler_create_info.flags = 0;
	sampler_create_info.magFilter = mag_filter == SAMPLER_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	sampler_create_info.minFilter = min_filter == SAMPLER_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	sampler_create_info.mipmapMode = mip_filter == SAMPLER_FILTER_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sampler_create_info.addressModeU = (VkSamplerAddressMode)p_state.repeat_u;
	sampler_create_info.addressModeV = (VkSamplerAddressMode)p_state.repeat_v;
	sampler_create_info.addressModeW = (VkSamplerAddressMode)p_state.repeat_w;
	sampler_create_info.mipLodBias = p_state.lod_bias;
	sampler_create_info.anisotropyEnable = p_state.use_anisotropy && (physical_device_features.samplerAnisotropy == VK_TRUE);
	sampler_create_info.maxAnisotropy = p_state.anisotropy_max;
	sampler_create_info.compareEnable = p_state.enable_compare;
	sampler_create_info.compareOp = (VkCompareOp)p_state.compare_op;
	sampler_create_info.minLod = p_state.min_lod;
	sampler_create_info.maxLod = p_state.max_lod;
	sampler_create_info.borderColor = (VkBorderColor)p_state.border_color;
	sampler_create_info.unnormalizedCoordinates = p_state.unnormalized_uvw;

	VkSampler vk_sampler = VK_NULL_HANDLE;
	VkResult res = vkCreateSampler(vk_device, &sampler_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SAMPLER), &vk_sampler);
	ERR_FAIL_COND_V_MSG(res, SamplerID(), vformat("Couldn't create Vulkan sampler (VkResult error %d).", res));

	return SamplerID(vk_sampler);
}

void RenderingDeviceDriverVulkan::sampler_free(SamplerID p_sampler) {
	vkDestroySampler(vk_device, (VkSampler)p_sampler.id, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SAMPLER));
}

bool RenderingDeviceDriverVulkan::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	ERR_FAIL_INDEX_V(p_format, DATA_FORMAT_MAX, false);
	switch (p_filter) {
		case SAMPLER_FILTER_NEAREST: {
			return true;
		}
		case SAMPLER_FILTER_LINEAR: {
			VkFormatProperties properties = {};
			vkGetPhysicalDeviceFormatProperties(physical_device, RD_TO_VK_FORMAT[p_format], &properties);
			return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
		}
	}
	return false;
}

/**********************/
/**** VERTEX ARRAY ****/
/**********************/

RDD::VertexFormatID RenderingDeviceDriverVulkan::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	for (const VertexAttribute &attribute : p_vertex_attribs) {
		ERR_FAIL_INDEX_V(attribute.format, DATA_FORMAT_MAX, VertexFormatID());
	}
	// Pre-bookkeep.
	VertexFormatInfo *vf_info = VersatileResource::allocate<VertexFormatInfo>(resources_allocator);

	vf_info->vk_bindings.reserve(p_vertex_bindings.size());
	for (const VertexAttributeBindingsMap::KV &E : p_vertex_bindings) {
		const VertexAttributeBinding &binding = E.value;
		VkVertexInputBindingDescription vk_binding = {};
		vk_binding.binding = E.key;
		vk_binding.stride = binding.stride;
		vk_binding.inputRate = binding.frequency == VERTEX_FREQUENCY_INSTANCE ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
		vf_info->vk_bindings.push_back(vk_binding);
	}
	vf_info->vk_attributes.resize(p_vertex_attribs.size());
	for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
		vf_info->vk_attributes[i] = {};
		vf_info->vk_attributes[i].binding = p_vertex_attribs[i].binding;
		vf_info->vk_attributes[i].location = p_vertex_attribs[i].location;
		vf_info->vk_attributes[i].format = RD_TO_VK_FORMAT[p_vertex_attribs[i].format];
		vf_info->vk_attributes[i].offset = p_vertex_attribs[i].offset;
	}

	vf_info->vk_create_info = {};
	vf_info->vk_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vf_info->vk_create_info.vertexBindingDescriptionCount = vf_info->vk_bindings.size();
	vf_info->vk_create_info.pVertexBindingDescriptions = vf_info->vk_bindings.ptr();
	vf_info->vk_create_info.vertexAttributeDescriptionCount = vf_info->vk_attributes.size();
	vf_info->vk_create_info.pVertexAttributeDescriptions = vf_info->vk_attributes.ptr();

	return VertexFormatID(vf_info);
}

void RenderingDeviceDriverVulkan::vertex_format_free(VertexFormatID p_vertex_format) {
	VertexFormatInfo *vf_info = (VertexFormatInfo *)p_vertex_format.id;
	VersatileResource::free(resources_allocator, vf_info);
}

/******************/
/**** BARRIERS ****/
/******************/

// RDD::PipelineStageBits == VkPipelineStageFlagBits.
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT, VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT, VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_GEOMETRY_SHADER_BIT, VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_FRAGMENT_DENSITY_PROCESS_BIT, VK_PIPELINE_STAGE_FRAGMENT_DENSITY_PROCESS_BIT_EXT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_RAY_TRACING_SHADER_BIT, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR));

// RDD::BarrierAccessBits == VkAccessFlagBits.
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_INDEX_READ_BIT, VK_ACCESS_INDEX_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_VERTEX_ATTRIBUTE_READ_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_UNIFORM_READ_BIT, VK_ACCESS_UNIFORM_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_HOST_READ_BIT, VK_ACCESS_HOST_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_HOST_WRITE_BIT, VK_ACCESS_HOST_WRITE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_WRITE_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT, VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_FRAGMENT_DENSITY_MAP_ATTACHMENT_READ_BIT, VK_ACCESS_FRAGMENT_DENSITY_MAP_READ_BIT_EXT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR));

static VkPipelineStageFlags _remove_pipeline_stage_shader_bits(VkPipelineStageFlags p_flags) {
	p_flags &= ~(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
			VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
			VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
			VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	return p_flags;
}

void RenderingDeviceDriverVulkan::command_pipeline_barrier(
		CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<MemoryAccessBarrier> p_memory_barriers,
		VectorView<BufferBarrier> p_buffer_barriers,
		VectorView<TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	ERR_FAIL_COND((p_memory_barriers.size() > 0 && !p_memory_barriers.ptr()) || (p_buffer_barriers.size() > 0 && !p_buffer_barriers.ptr()) || (p_texture_barriers.size() > 0 && !p_texture_barriers.ptr()) || (p_acceleration_structure_barriers.size() > 0 && !p_acceleration_structure_barriers.ptr()));
	for (uint32_t i = 0; i < p_texture_barriers.size(); i++) {
		ERR_FAIL_INDEX(p_texture_barriers[i].prev_layout, TEXTURE_LAYOUT_MAX);
		ERR_FAIL_INDEX(p_texture_barriers[i].next_layout, TEXTURE_LAYOUT_MAX);
	}

	// ange_vk_barrier_heap_fallback_v1
	TightLocalVector<VkMemoryBarrier> heap_memory_barriers;
	VkMemoryBarrier *vk_memory_barriers = nullptr;
	if (p_memory_barriers.size() > 64) {
		heap_memory_barriers.resize(p_memory_barriers.size());
		vk_memory_barriers = heap_memory_barriers.ptr();
	} else {
		vk_memory_barriers = ALLOCA_ARRAY(VkMemoryBarrier, p_memory_barriers.size());
	}
	bool qcom_widen_dst_all_commands = false;
	for (uint32_t i = 0; i < p_memory_barriers.size(); i++) {
		vk_memory_barriers[i] = {};
		vk_memory_barriers[i].sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		vk_memory_barriers[i].srcAccessMask = _rd_to_vk_access_flags(p_memory_barriers[i].src_access) & ~VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		vk_memory_barriers[i].dstAccessMask = _rd_to_vk_access_flags(p_memory_barriers[i].dst_access) & ~VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		if (unlikely(qualcomm_vk11_barrier_errata) &&
				(vk_memory_barriers[i].srcAccessMask & (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)) != 0u) {
			vk_memory_barriers[i].srcAccessMask |= VK_ACCESS_MEMORY_WRITE_BIT;
			vk_memory_barriers[i].dstAccessMask |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			qcom_widen_dst_all_commands = true;
		}
	}

	TightLocalVector<VkBufferMemoryBarrier> heap_buffer_barriers;
	VkBufferMemoryBarrier *vk_buffer_barriers = nullptr;
	if (p_buffer_barriers.size() > 64) {
		heap_buffer_barriers.resize(p_buffer_barriers.size());
		vk_buffer_barriers = heap_buffer_barriers.ptr();
	} else {
		vk_buffer_barriers = ALLOCA_ARRAY(VkBufferMemoryBarrier, p_buffer_barriers.size());
	}
	for (uint32_t i = 0; i < p_buffer_barriers.size(); i++) {
		vk_buffer_barriers[i] = {};
		vk_buffer_barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		vk_buffer_barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_buffer_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_buffer_barriers[i].srcAccessMask = _rd_to_vk_access_flags(p_buffer_barriers[i].src_access) & ~VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		vk_buffer_barriers[i].dstAccessMask = _rd_to_vk_access_flags(p_buffer_barriers[i].dst_access) & ~VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		vk_buffer_barriers[i].buffer = ((const BufferInfo *)p_buffer_barriers[i].buffer.id)->vk_buffer;
		vk_buffer_barriers[i].offset = p_buffer_barriers[i].offset;
		vk_buffer_barriers[i].size = p_buffer_barriers[i].size;
	}

	TightLocalVector<VkImageMemoryBarrier> heap_image_barriers;
	VkImageMemoryBarrier *vk_image_barriers = nullptr;
	if (p_texture_barriers.size() > 64) {
		heap_image_barriers.resize(p_texture_barriers.size());
		vk_image_barriers = heap_image_barriers.ptr();
	} else {
		vk_image_barriers = ALLOCA_ARRAY(VkImageMemoryBarrier, p_texture_barriers.size());
	}
	for (uint32_t i = 0; i < p_texture_barriers.size(); i++) {
		const TextureInfo *tex_info = (const TextureInfo *)p_texture_barriers[i].texture.id;
		vk_image_barriers[i] = {};
		vk_image_barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		vk_image_barriers[i].srcAccessMask = _rd_to_vk_access_flags(p_texture_barriers[i].src_access);
		vk_image_barriers[i].dstAccessMask = _rd_to_vk_access_flags(p_texture_barriers[i].dst_access);
		vk_image_barriers[i].oldLayout = RD_TO_VK_LAYOUT[p_texture_barriers[i].prev_layout];
		vk_image_barriers[i].newLayout = RD_TO_VK_LAYOUT[p_texture_barriers[i].next_layout];
		vk_image_barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_image_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_image_barriers[i].image = tex_info->vk_view_create_info.image;
		vk_image_barriers[i].subresourceRange.aspectMask = (VkImageAspectFlags)p_texture_barriers[i].subresources.aspect;
		vk_image_barriers[i].subresourceRange.baseMipLevel = p_texture_barriers[i].subresources.base_mipmap;
		vk_image_barriers[i].subresourceRange.levelCount = p_texture_barriers[i].subresources.mipmap_count;
		vk_image_barriers[i].subresourceRange.baseArrayLayer = p_texture_barriers[i].subresources.base_layer;
		vk_image_barriers[i].subresourceRange.layerCount = p_texture_barriers[i].subresources.layer_count;
	}

	VkPipelineStageFlags src_stage_flags = _rd_to_vk_pipeline_stages(p_src_stages);
	VkPipelineStageFlags dst_stage_flags = _rd_to_vk_pipeline_stages(p_dst_stages);
	VkPipelineStageFlags accel_src_stages = src_stage_flags;
	VkPipelineStageFlags accel_dst_stages = dst_stage_flags;
	if (unlikely(qcom_widen_dst_all_commands)) {
		dst_stage_flags |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	}

	VkBufferMemoryBarrier *vk_accel_barriers = ALLOCA_ARRAY(VkBufferMemoryBarrier, p_acceleration_structure_barriers.size());
	for (uint32_t i = 0; i < p_acceleration_structure_barriers.size(); i++) {
		VkAccessFlags src_access = _rd_to_vk_access_flags(p_acceleration_structure_barriers[i].src_access);
		VkAccessFlags dst_access = _rd_to_vk_access_flags(p_acceleration_structure_barriers[i].dst_access);

		if (!ray_query_support) {
			// If the rayQuery feature is not enabled and a memory barrier srcAccessMask includes
			// VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR, srcStageMask must not include any of the
			// VK_PIPELINE_STAGE_*_SHADER_BIT stages except VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR
			if ((src_access & VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR) != 0) {
				accel_src_stages &= _remove_pipeline_stage_shader_bits(accel_src_stages);
			}

			// If the rayQuery feature is not enabled and a memory barrier dstAccessMask includes
			// VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR, dstStageMask must not include any of the
			// VK_PIPELINE_STAGE_*_SHADER_BIT stages except VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR
			if ((dst_access & VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR) != 0) {
				accel_dst_stages = _remove_pipeline_stage_shader_bits(accel_dst_stages);
			}
		}

		const AccelerationStructureInfo *accel_info = (const AccelerationStructureInfo *)p_acceleration_structure_barriers[i].acceleration_structure.id;
		vk_accel_barriers[i] = {};
		vk_accel_barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		vk_accel_barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_accel_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		vk_accel_barriers[i].srcAccessMask = src_access;
		vk_accel_barriers[i].dstAccessMask = dst_access;
		vk_accel_barriers[i].buffer = ((const BufferInfo *)accel_info->buffer.id)->vk_buffer;
		vk_accel_barriers[i].offset = p_acceleration_structure_barriers[i].offset;
		vk_accel_barriers[i].size = p_acceleration_structure_barriers[i].size;
	}

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCmdPipelineBarrier MEMORY %d BUFFER %d TEXTURE %d ACCELERATION STRUCTURE %d", p_memory_barriers.size(), p_buffer_barriers.size(), p_texture_barriers.size(), p_acceleration_structure_barriers.size()));
	for (uint32_t i = 0; i < p_memory_barriers.size(); i++) {
		print_line(vformat("  VkMemoryBarrier #%d src 0x%uX dst 0x%uX", i, vk_memory_barriers[i].srcAccessMask, vk_memory_barriers[i].dstAccessMask));
	}

	for (uint32_t i = 0; i < p_buffer_barriers.size(); i++) {
		print_line(vformat("  VkBufferMemoryBarrier #%d src 0x%uX dst 0x%uX buffer 0x%ux", i, vk_buffer_barriers[i].srcAccessMask, vk_buffer_barriers[i].dstAccessMask, uint64_t(vk_buffer_barriers[i].buffer)));
	}

	for (uint32_t i = 0; i < p_texture_barriers.size(); i++) {
		print_line(vformat("  VkImageMemoryBarrier #%d src 0x%uX dst 0x%uX image 0x%ux old %d new %d (%d %d %d %d)", i, vk_image_barriers[i].srcAccessMask, vk_image_barriers[i].dstAccessMask,
				uint64_t(vk_image_barriers[i].image), vk_image_barriers[i].oldLayout, vk_image_barriers[i].newLayout, vk_image_barriers[i].subresourceRange.baseMipLevel, vk_image_barriers[i].subresourceRange.levelCount,
				vk_image_barriers[i].subresourceRange.baseArrayLayer, vk_image_barriers[i].subresourceRange.layerCount));
	}

	for (uint32_t i = 0; i < p_acceleration_structure_barriers.size(); i++) {
		print_line(vformat("  VkBufferMemoryBarrier #%d src 0x%uX dst 0x%uX acceleration structure buffer 0x%ux", i, vk_accel_barriers[i].srcAccessMask, vk_accel_barriers[i].dstAccessMask, uint64_t(vk_accel_barriers[i].buffer)));
	}
#endif

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdPipelineBarrier(
			command_buffer->vk_command_buffer,
			src_stage_flags,
			dst_stage_flags,
			0,
			p_memory_barriers.size(), vk_memory_barriers,
			p_buffer_barriers.size(), vk_buffer_barriers,
			p_texture_barriers.size(), vk_image_barriers);

	if (p_acceleration_structure_barriers.size() > 0) {
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				accel_src_stages,
				accel_dst_stages,
				0,
				0, nullptr,
				p_acceleration_structure_barriers.size(), vk_accel_barriers,
				0, nullptr);
	}
}

/****************/
/**** FENCES ****/
/****************/

void RenderingDeviceDriverVulkan::_dispatch_wave_completions(LocalVector<PendingWaveCompletion> &p_list, bool p_succeeded) {
	for (uint32_t i = 0; i < p_list.size(); ++i) {
		const PendingWaveCompletion &item = p_list[i];
		if (item.cb != nullptr) {
			item.cb(item.userdata, item.exec_seq, p_succeeded, false);
		}
	}
	p_list.clear();
}

void RenderingDeviceDriverVulkan::_poll_pending_wave_completions() {
	if (pending_wave_completion_count.load(std::memory_order_acquire) == 0u) {
		return;
	}
	LocalVector<PendingWaveCompletion> ready_callbacks;
	LocalVector<PendingWaveCompletion> failed_callbacks;
	{
		if (!native_call_mutex.try_lock()) {
			return;
		}
		for (uint32_t i = 0; i < native_calls.size(); ++i) {
			NativeCall *call = native_calls[i];
			if (call->submitting || call->wave_completions.is_empty()) {
				continue;
			}
			const VkResult submit_res = VkResult(call->submit_result.load(std::memory_order_acquire));
			if (submit_res != VK_SUCCESS) {
				const uint32_t drained = call->wave_completions.size();
				for (uint32_t w = 0; w < drained; ++w) {
					failed_callbacks.push_back(call->wave_completions[w]);
				}
				call->wave_completions.clear();
				pending_wave_completion_count.fetch_sub(drained, std::memory_order_acq_rel);
				continue;
			}
			bool is_done = call->completed.load(std::memory_order_acquire);
			if (!is_done && call->fence != VK_NULL_HANDLE) {
				VkResult status = vkGetFenceStatus(vk_device, call->fence);
				if (status == VK_SUCCESS) {
					call->completed.store(true, std::memory_order_release);
					is_done = true;
				}
			}
			if (is_done) {
				const uint32_t drained = call->wave_completions.size();
				for (uint32_t w = 0; w < drained; ++w) {
					ready_callbacks.push_back(call->wave_completions[w]);
				}
				call->wave_completions.clear();
				pending_wave_completion_count.fetch_sub(drained, std::memory_order_acq_rel);
			}
		}
		native_call_mutex.unlock();
	}
	if (!ready_callbacks.is_empty()) {
		_dispatch_wave_completions(ready_callbacks, true);
	}
	if (!failed_callbacks.is_empty()) {
		_dispatch_wave_completions(failed_callbacks, false);
	}
}

void RenderingDeviceDriverVulkan::poll_wave_completions() {
	_poll_pending_wave_completions();
}

Error RenderingDeviceDriverVulkan::_native_call_prepare(Fence *fence, uint32_t queue, NativeCall *&out) {
	out = nullptr;
	uint64_t registry = 0, epoch = 0;
	session_loss_identity(registry, epoch);
	uint64_t serial = next_native_call_serial.load();
	while (serial) {
		if (next_native_call_serial.compare_exchange_weak(serial, serial + 1)) {
			break;
		}
	}
	if (!serial) {
		return ERR_UNAVAILABLE;
	}
	auto *call = memnew(NativeCall);
	call->serial = serial;
	call->queue = queue;
	call->registry = registry;
	call->epoch = epoch;
	call->fence_owned = fence != nullptr;
	call->owns_fence = fence == nullptr;
	if (fence) {
		call->fence = fence->vk_fence;
	} else {
		{
			MutexLock pool_lock(native_call_mutex);
			if (!free_native_fences.is_empty()) {
				call->fence = free_native_fences[free_native_fences.size() - 1];
				free_native_fences.resize(free_native_fences.size() - 1);
			}
		}
		if (call->fence == VK_NULL_HANDLE) {
			VkFenceCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			const auto result = vkCreateFence(vk_device, &info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE), &call->fence);
			if (result != VK_SUCCESS) {
				memdelete(call);
				if (result == VK_ERROR_DEVICE_LOST) {
					if (epoch) {
						notify_session_device_lost(registry, epoch);
					} else {
						// Synchronous Vulkan observation still has the stored original
						// owner. Registration may have occurred after source creation.
						notify_session_device_lost();
					}
				}
				return ERR_CANT_CREATE;
			}
		}
	}
	// Ordinary submit callers cannot retry a bookkeeping-lock refusal: they
	// poison the worker or frame. Serialize this reservation only; native
	// observation and typed maintenance retain their bounded try-lock behavior.
	native_call_mutex.lock();
	if (fence && (fence->armed || fence->native_call)) {
		native_call_mutex.unlock();
		memdelete(call);
		return ERR_BUSY;
	}
	native_calls.push_back(call);
	if (fence) {
		fence->native_call = call;
	}
	native_call_mutex.unlock();
	out = call;
	return OK;
}
void RenderingDeviceDriverVulkan::_native_call_abort(NativeCall *call) {
	LocalVector<PendingWaveCompletion> aborted_waves;
	{
		MutexLock lock(native_call_mutex);
		CRASH_COND(!call->submitting || call->observers || call->waiters);
		if (!call->wave_completions.is_empty()) {
			pending_wave_completion_count.fetch_sub(call->wave_completions.size(), std::memory_order_acq_rel);
			aborted_waves = std::move(call->wave_completions);
		}
		// No native submit occurred and no call fact was published. Dispose only
		// the unpublished reservation; never manufacture a completion for it.
		if (call->owns_fence && call->fence) {
			if (free_native_fences.size() < 32 && vkResetFences(vk_device, 1, &call->fence) == VK_SUCCESS) {
				free_native_fences.push_back(call->fence);
			} else {
				vkDestroyFence(vk_device, call->fence, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE));
			}
			call->fence = VK_NULL_HANDLE;
		}
		bool found = false;
		for (uint32_t i = 0; i < native_calls.size(); ++i) {
			if (native_calls[i] == call) {
				native_calls.remove_at_unordered(i);
				memdelete(call);
				found = true;
				break;
			}
		}
		CRASH_COND(!found);
	}
	if (!aborted_waves.is_empty()) {
		_dispatch_wave_completions(aborted_waves, false);
	}
}
void RenderingDeviceDriverVulkan::_native_call_collect_locked(NativeCall *call, LocalVector<PendingWaveCompletion> &r_completed_waves) {
	if (!call->source_returned || call->observers || call->waiters) {
		return;
	}
	CRASH_COND(!call->completed.load(std::memory_order_acquire));
	if (!call->wave_completions.is_empty()) {
		const uint32_t drained = call->wave_completions.size();
		for (uint32_t w = 0; w < drained; ++w) {
			r_completed_waves.push_back(call->wave_completions[w]);
		}
		call->wave_completions.clear();
		pending_wave_completion_count.fetch_sub(drained, std::memory_order_acq_rel);
	}
	if (call->owns_fence && call->fence) {
		if (free_native_fences.size() < 32 && vkResetFences(vk_device, 1, &call->fence) == VK_SUCCESS) {
			free_native_fences.push_back(call->fence);
		} else {
			vkDestroyFence(vk_device, call->fence, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE));
		}
		call->fence = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < native_calls.size(); ++i) {
		if (native_calls[i] == call) {
			CRASH_COND(!call->wave_completions.is_empty());
			native_calls.remove_at_unordered(i);
			memdelete(call);
			return;
		}
	}
	CRASH_NOW();
}
void RenderingDeviceDriverVulkan::_native_fence_return_locked(Fence *fence, LocalVector<PendingWaveCompletion> &r_completed_waves) {
	auto *call = fence->native_call;
	if (!call) {
		return;
	}
	CRASH_COND(!call->completed.load(std::memory_order_acquire) || call->waiters || call->submitting || VkResult(call->submit_result.load(std::memory_order_acquire)) != VK_SUCCESS);
	if (!call->wave_completions.is_empty()) {
		const uint32_t drained = call->wave_completions.size();
		for (uint32_t w = 0; w < drained; ++w) {
			r_completed_waves.push_back(call->wave_completions[w]);
		}
		call->wave_completions.clear();
		pending_wave_completion_count.fetch_sub(drained, std::memory_order_acq_rel);
	}
	call->fence = VK_NULL_HANDLE;
	call->fence_owned = false;
	call->source_returned = true;
	fence->native_call = nullptr;
	_native_call_collect_locked(call, r_completed_waves);
}
RenderingDeviceDriver::FencePollResult RenderingDeviceDriverVulkan::native_call_poll(uint64_t serial) {
	FencePollResult out;
	if (!serial || !native_call_mutex.try_lock()) {
		return out;
	}
	uint64_t registry = 0, epoch = 0;
	bool lost = false;
	LocalVector<PendingWaveCompletion> completed_waves;
	for (auto *call : native_calls) {
		if (call->serial == serial) {
			out.completed_serial = serial;
			if (call->submitting) {
				break;
			}
			const VkResult submit_res = VkResult(call->submit_result.load(std::memory_order_acquire));
			if (submit_res != VK_SUCCESS) {
				out.native_error = true;
				out.native_code = submit_res;
				break;
			}
			VkResult result = VK_SUCCESS;
			if (!call->completed.load(std::memory_order_acquire)) {
#ifdef TESTS_ENABLED
				if (test_fence_fault_phase == 1) {
					result = test_fence_fault_result;
				} else {
					result = vkGetFenceStatus(vk_device, call->fence);
				}
#else
				result = vkGetFenceStatus(vk_device, call->fence);
#endif
			}
			if (result == VK_SUCCESS) {
				call->completed.store(true, std::memory_order_release);
				out.completed = true;
				if (!call->wave_completions.is_empty()) {
					pending_wave_completion_count.fetch_sub(call->wave_completions.size(), std::memory_order_acq_rel);
					completed_waves = std::move(call->wave_completions);
				}
			} else if (result != VK_NOT_READY) {
				out.native_error = true;
			}
			out.native_code = result;
			lost = result == VK_ERROR_DEVICE_LOST;
			registry = call->registry;
			epoch = call->epoch;
			break;
		}
	}
	native_call_mutex.unlock();
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	if (lost) {
		if (epoch) {
			notify_session_device_lost(registry, epoch);
		} else {
			// Synchronous Vulkan observation still has the stored original
			// owner. Registration may have occurred after source creation.
			notify_session_device_lost();
		}
	}
	return out;
}
RenderingDeviceDriver::FencePollResult RenderingDeviceDriverVulkan::native_call_wait(uint64_t serial) {
	FencePollResult out;
	NativeCall *selected = nullptr;
	VkFence source = VK_NULL_HANDLE;
	uint64_t registry = 0, epoch = 0;
	LocalVector<PendingWaveCompletion> completed_waves;
	{
		MutexLock lock(native_call_mutex);
		for (auto *call : native_calls) {
			if (call->serial == serial) {
				out.completed_serial = serial;
				if (call->submitting) {
					return out;
				}
				const VkResult submit_res = VkResult(call->submit_result.load(std::memory_order_acquire));
				if (submit_res != VK_SUCCESS) {
					out.native_error = true;
					out.native_code = submit_res;
					return out;
				}
				if (call->completed.load(std::memory_order_acquire)) {
					out.completed = true;
					if (!call->wave_completions.is_empty()) {
						pending_wave_completion_count.fetch_sub(call->wave_completions.size(), std::memory_order_acq_rel);
						completed_waves = std::move(call->wave_completions);
					}
					break;
				}
				if (call->waiters == UINT32_MAX) {
					return out;
				}
				++call->waiters;
				selected = call;
				source = call->fence;
				registry = call->registry;
				epoch = call->epoch;
				break;
			}
		}
	}
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	if (out.completed || !selected) {
		return out;
	}
	VkResult result;
#ifdef TESTS_ENABLED
	if (test_fence_fault_phase == 2) {
		result = test_fence_fault_result;
	} else {
		result = vkWaitForFences(vk_device, 1, &source, VK_TRUE, UINT64_MAX);
	}
#else
	result = vkWaitForFences(vk_device, 1, &source, VK_TRUE, UINT64_MAX);
#endif
	{
		MutexLock lock(native_call_mutex);
		CRASH_COND(!selected->waiters);
		--selected->waiters;
		if (result == VK_SUCCESS) {
			selected->completed.store(true, std::memory_order_release);
			if (!selected->wave_completions.is_empty()) {
				pending_wave_completion_count.fetch_sub(selected->wave_completions.size(), std::memory_order_acq_rel);
				completed_waves = std::move(selected->wave_completions);
			}
		}
		out.completed = result == VK_SUCCESS;
		out.native_error = result != VK_SUCCESS;
		out.native_code = result;
		native_call_returned.notify_all();
		_native_call_collect_locked(selected, completed_waves);
	}
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	if (result == VK_ERROR_DEVICE_LOST) {
		if (epoch) {
			notify_session_device_lost(registry, epoch);
		} else {
			// Synchronous Vulkan observation still has the stored original
			// owner. Registration may have occurred after source creation.
			notify_session_device_lost();
		}
	}
	return out;
}
Error RenderingDeviceDriverVulkan::native_call_retain(uint64_t serial) {
	if (!native_call_mutex.try_lock()) {
		return ERR_BUSY;
	}
	for (auto *call : native_calls) {
		if (call->serial == serial) {
			if (call->submitting) {
				native_call_mutex.unlock();
				return ERR_BUSY;
			}
			if (call->observers == UINT32_MAX) {
				native_call_mutex.unlock();
				return ERR_PARAMETER_RANGE_ERROR;
			}
			++call->observers;
			native_call_mutex.unlock();
			return OK;
		}
	}
	native_call_mutex.unlock();
	return ERR_DOES_NOT_EXIST;
}
Error RenderingDeviceDriverVulkan::native_call_release(uint64_t serial) {
	if (!native_call_mutex.try_lock()) {
		return ERR_BUSY;
	}
	LocalVector<PendingWaveCompletion> completed_waves;
	for (auto *call : native_calls) {
		if (call->serial == serial) {
			if (!call->observers) {
				native_call_mutex.unlock();
				return ERR_DOES_NOT_EXIST;
			}
			--call->observers;
			_native_call_collect_locked(call, completed_waves);
			native_call_mutex.unlock();
			if (!completed_waves.is_empty()) {
				_dispatch_wave_completions(completed_waves, true);
			}
			return OK;
		}
	}
	native_call_mutex.unlock();
	return ERR_DOES_NOT_EXIST;
}
Error RenderingDeviceDriverVulkan::native_call_recycle(uint64_t serial) {
	return _native_call_recycle(serial, false);
}
Error RenderingDeviceDriverVulkan::native_call_recycle_wait(uint64_t serial) {
	return _native_call_recycle(serial, true);
}
Error RenderingDeviceDriverVulkan::_native_call_recycle(uint64_t serial, bool p_blocking) {
	std::optional<MutexLock<BinaryMutex>> blocking_lock;
	if (p_blocking) {
		blocking_lock.emplace(native_call_mutex);
	} else if (!native_call_mutex.try_lock()) {
		return ERR_BUSY;
	}
	auto unlock = [&] {
		if (blocking_lock) {
			blocking_lock.reset();
		} else {
			native_call_mutex.unlock();
		}
	};
	for (auto *call : native_calls) {
		if (call->serial == serial) {
			if (p_blocking) {
				while (call->waiters) {
#ifdef TESTS_ENABLED
					test_native_recycle_cv_waiting.store(serial);
#endif
					native_call_returned.wait(*blocking_lock);
#ifdef TESTS_ENABLED
					test_native_recycle_cv_waiting.store(0);
#endif
					// Original source ownership can return while the CV releases
					// the lock. No observer is implied by this maintenance call.
					// Revalidate identity before touching the cell again.
					call = nullptr;
					for (auto *candidate : native_calls) {
						if (candidate->serial == serial) {
							call = candidate;
							break;
						}
					}
					if (!call) {
						unlock();
						return ERR_DOES_NOT_EXIST;
					}
				}
			}
			if (call->submitting || VkResult(call->submit_result.load(std::memory_order_acquire)) != VK_SUCCESS || !call->completed.load(std::memory_order_acquire) || call->waiters) {
				unlock();
				return ERR_BUSY;
			}
			LocalVector<PendingWaveCompletion> completed_waves;
			if (!call->wave_completions.is_empty()) {
				pending_wave_completion_count.fetch_sub(call->wave_completions.size(), std::memory_order_acq_rel);
				completed_waves = std::move(call->wave_completions);
			}
			if (!call->fence_owned) {
				call->source_returned = true;
				_native_call_collect_locked(call, completed_waves);
			}
			unlock();
			if (!completed_waves.is_empty()) {
				_dispatch_wave_completions(completed_waves, true);
			}
			return OK;
		}
	}
	unlock();
	return ERR_DOES_NOT_EXIST;
}

RDD::FenceID RenderingDeviceDriverVulkan::fence_create() {
	VkFence vk_fence = VK_NULL_HANDLE;
	VkFenceCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	VkResult err = vkCreateFence(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE), &vk_fence);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, FenceID(), vformat("Couldn't create Vulkan fence (VkResult error %d).", err));

	Fence *fence = memnew(Fence);
	fence->vk_fence = vk_fence;
	fence->queue_signaled_from = nullptr;
	return FenceID(fence);
}

Error RenderingDeviceDriverVulkan::fence_wait(FenceID p_fence) {
	Fence *fence = (Fence *)(p_fence.id);
	if (fence->native_call && VkResult(fence->native_call->submit_result.load(std::memory_order_acquire)) != VK_SUCCESS) {
		return FAILED;
	}
	std::optional<MutexLock<BinaryMutex>> reset_lock;
	LocalVector<PendingWaveCompletion> completed_waves;
	const auto observed = vulkan_fence_wait_and_reset(
			[&] {
#ifdef TESTS_ENABLED
				if (test_fence_fault_phase == 1) {
					return test_fence_fault_result;
				}
#endif
				return vkGetFenceStatus(vk_device, fence->vk_fence);
			},
			[&] {
#ifdef TESTS_ENABLED
				if (test_fence_fault_phase == 2) {
					return test_fence_fault_result;
				}
#endif
				return vkWaitForFences(vk_device, 1, &fence->vk_fence, VK_TRUE, UINT64_MAX);
			},
			[&] {
				if (fence->native_call) {
					fence->native_call->completed.store(true, std::memory_order_release);
					reset_lock.emplace(native_call_mutex);
					if (!fence->native_call->wave_completions.is_empty()) {
						pending_wave_completion_count.fetch_sub(fence->native_call->wave_completions.size(), std::memory_order_acq_rel);
						completed_waves = std::move(fence->native_call->wave_completions);
					}
					while (fence->native_call->waiters) {
						native_call_returned.wait(*reset_lock);
					}
				}
#ifdef TESTS_ENABLED
				if (test_fence_fault_phase == 3) {
					return test_fence_fault_result;
				}
#endif
				return vkResetFences(vk_device, 1, &fence->vk_fence);
			});
	if (reset_lock) {
		if (observed.result == VK_SUCCESS) {
			_native_fence_return_locked(fence, completed_waves);
		}
		reset_lock.reset();
	}
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	if (observed.result == VK_SUCCESS) {
		fence->completed_serial = fence->submission_serial;
		fence->armed = false;
		fence->observed = false;
	}
	if (observed.result == VK_ERROR_DEVICE_LOST) {
		notify_session_device_lost();
	}
	ERR_FAIL_COND_V_MSG(observed.result != VK_SUCCESS, FAILED, vformat("Vulkan fence phase %d failed (VkResult error %d).", observed.phase, observed.result));

	if (fence->queue_signaled_from != nullptr) {
		// Release all semaphores that the command queue associated to the fence waited on the last time it was submitted.
		LocalVector<Pair<Fence *, uint32_t>> &pairs = fence->queue_signaled_from->image_semaphores_for_fences;
		uint32_t i = 0;
		while (i < pairs.size()) {
			if (pairs[i].first == fence) {
				_release_image_semaphore(fence->queue_signaled_from, pairs[i].second, true);
				fence->queue_signaled_from->free_image_semaphores.push_back(pairs[i].second);
				pairs.remove_at(i);
			} else {
				i++;
			}
		}

		fence->queue_signaled_from = nullptr;
	}

	return OK;
}

RenderingDeviceDriver::FencePollResult RenderingDeviceDriverVulkan::fence_poll(FenceID p_fence, uint64_t p_expected_submission_serial) {
	Fence *fence = (Fence *)(p_fence.id);
	if (fence->native_call) {
		const VkResult submit_res = VkResult(fence->native_call->submit_result.load(std::memory_order_acquire));
		if (submit_res != VK_SUCCESS) {
			FencePollResult failed;
			failed.completed_serial = fence->submission_serial;
			failed.native_error = true;
			failed.native_code = submit_res;
			return failed;
		}
	}
	VkResult result;
#ifdef TESTS_ENABLED
	if (test_fence_fault_phase == 1) {
		result = test_fence_fault_result;
	} else {
		result = vkGetFenceStatus(vk_device, fence->vk_fence);
	}
#else
	result = vkGetFenceStatus(vk_device, fence->vk_fence);
#endif
	if (result == VK_ERROR_DEVICE_LOST) {
		notify_session_device_lost();
	}
	FencePollResult out;
	out.completed_serial = fence->submission_serial;
	out.native_code = static_cast<int64_t>(result);
	if (result == VK_SUCCESS) {
		LocalVector<PendingWaveCompletion> completed_waves;
		if (fence->native_call) {
			fence->native_call->completed.store(true, std::memory_order_release);
			if (native_call_mutex.try_lock()) {
				if (fence->native_call && !fence->native_call->wave_completions.is_empty()) {
					pending_wave_completion_count.fetch_sub(fence->native_call->wave_completions.size(), std::memory_order_acq_rel);
					completed_waves = std::move(fence->native_call->wave_completions);
				}
				native_call_mutex.unlock();
			}
		}
		if (!completed_waves.is_empty()) {
			_dispatch_wave_completions(completed_waves, true);
		}
		if (fence->armed && p_expected_submission_serial != 0 && p_expected_submission_serial == fence->submission_serial) {
			out.completed = true;
			out.completed_serial = fence->submission_serial;
			fence->observed = true;
		}
	} else if (result != VK_NOT_READY) {
		// Preserve device-lost and other raw errors for the typed owner.
		out.completed = false;
		out.native_error = true;
	}
	return out;
}

RenderingDeviceDriver::FencePollResult RenderingDeviceDriverVulkan::fence_wait_observed(FenceID p_fence, uint64_t p_expected_submission_serial) {
	Fence *fence = (Fence *)(p_fence.id);
	FencePollResult out;
	out.completed_serial = fence->submission_serial;
	if (!fence->armed || p_expected_submission_serial == 0 || p_expected_submission_serial != fence->submission_serial) {
		out.native_error = true;
		out.native_code = ERR_INVALID_PARAMETER;
		return out;
	}
	if (fence->native_call) {
		const VkResult submit_res = VkResult(fence->native_call->submit_result.load(std::memory_order_acquire));
		if (submit_res != VK_SUCCESS) {
			out.native_error = true;
			out.native_code = submit_res;
			return out;
		}
	}
	VkResult result;
#ifdef TESTS_ENABLED
	if (test_fence_fault_phase == 2) {
		result = test_fence_fault_result;
	} else {
		result = vkWaitForFences(vk_device, 1, &fence->vk_fence, VK_TRUE, UINT64_MAX);
	}
#else
	result = vkWaitForFences(vk_device, 1, &fence->vk_fence, VK_TRUE, UINT64_MAX);
#endif
	if (result == VK_ERROR_DEVICE_LOST) {
		notify_session_device_lost();
	}
	if (result != VK_SUCCESS) {
		out.native_error = true;
		out.native_code = static_cast<int64_t>(result);
		return out;
	}
	if (fence->native_call) {
		fence->native_call->completed.store(true, std::memory_order_release);
	}
	return fence_poll(p_fence, p_expected_submission_serial);
}

Error RenderingDeviceDriverVulkan::fence_recycle(FenceID p_fence, uint64_t p_completed_serial) {
	return _fence_recycle(p_fence, p_completed_serial, false);
}
Error RenderingDeviceDriverVulkan::fence_recycle_wait(FenceID p_fence, uint64_t p_completed_serial) {
	return _fence_recycle(p_fence, p_completed_serial, true);
}
Error RenderingDeviceDriverVulkan::_fence_recycle(FenceID p_fence, uint64_t p_completed_serial, bool p_blocking) {
	Fence *fence = (Fence *)(p_fence.id);
	if (p_completed_serial == 0 || p_completed_serial != fence->submission_serial || p_completed_serial <= fence->completed_serial || !fence->armed || !fence->observed) {
		return ERR_INVALID_PARAMETER;
	}
	std::optional<MutexLock<BinaryMutex>> blocking_lock;
	if (p_blocking) {
		blocking_lock.emplace(native_call_mutex);
	} else if (!native_call_mutex.try_lock()) {
		return ERR_BUSY;
	}
	auto unlock = [&] {
		if (blocking_lock) {
			blocking_lock.reset();
		} else {
			native_call_mutex.unlock();
		}
	};
	LocalVector<PendingWaveCompletion> completed_waves;
	if (fence->native_call) {
		auto *call = fence->native_call;
		if (p_blocking) {
			while (call->waiters) {
				native_call_returned.wait(*blocking_lock);
			}
		}
		if (call->submitting || VkResult(call->submit_result.load(std::memory_order_acquire)) != VK_SUCCESS || call->waiters) {
			unlock();
			return ERR_BUSY;
		}
		call->completed.store(true, std::memory_order_release);
		if (!call->wave_completions.is_empty()) {
			pending_wave_completion_count.fetch_sub(call->wave_completions.size(), std::memory_order_acq_rel);
			completed_waves = std::move(call->wave_completions);
		}
	}
	VkResult result;
#ifdef TESTS_ENABLED
	if (test_fence_fault_phase == 3) {
		result = test_fence_fault_result;
	} else {
		result = vkResetFences(vk_device, 1, &fence->vk_fence);
	}
#else
	result = vkResetFences(vk_device, 1, &fence->vk_fence);
#endif
	if (result == VK_SUCCESS) {
		_native_fence_return_locked(fence, completed_waves);
	}
	unlock();
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	if (result == VK_ERROR_DEVICE_LOST) {
		notify_session_device_lost();
	}
	if (result != VK_SUCCESS) {
		return ERR_CANT_CREATE;
	}
	if (fence->queue_signaled_from != nullptr) {
		LocalVector<Pair<Fence *, uint32_t>> &pairs = fence->queue_signaled_from->image_semaphores_for_fences;
		for (uint32_t i = 0; i < pairs.size();) {
			if (pairs[i].first == fence) {
				_release_image_semaphore(fence->queue_signaled_from, pairs[i].second, true);
				fence->queue_signaled_from->free_image_semaphores.push_back(pairs[i].second);
				pairs.remove_at(i);
			} else {
				i++;
			}
		}
		fence->queue_signaled_from = nullptr;
	}
	fence->completed_serial = p_completed_serial;
	fence->armed = false;
	fence->observed = false;
	return OK;
}

void RenderingDeviceDriverVulkan::fence_free(FenceID p_fence) {
	auto *fence = (Fence *)p_fence.id;
	LocalVector<PendingWaveCompletion> completed_waves;
	{
		MutexLock lock(native_call_mutex);
		if (fence->native_call) {
			auto *call = fence->native_call;
			ERR_FAIL_COND_MSG(call->submitting || call->submit_result != VK_SUCCESS || !call->completed.load(), "Vulkan fence still owns an unresolved native submission.");
			while (call->waiters) {
				native_call_returned.wait(lock);
			}
		}
		vkDestroyFence(vk_device, fence->vk_fence, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE));
		_native_fence_return_locked(fence, completed_waves);
	}
	if (!completed_waves.is_empty()) {
		_dispatch_wave_completions(completed_waves, true);
	}
	memdelete(fence);
}

/********************/
/**** SEMAPHORES ****/
/********************/

RDD::SemaphoreID RenderingDeviceDriverVulkan::semaphore_create() {
	VkSemaphore semaphore = VK_NULL_HANDLE;
	VkSemaphoreCreateInfo create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkResult err = vkCreateSemaphore(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE), &semaphore);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, SemaphoreID(), vformat("Couldn't create Vulkan semaphore (VkResult error %d).", err));

	return SemaphoreID(semaphore);
}

void RenderingDeviceDriverVulkan::semaphore_free(SemaphoreID p_semaphore) {
	vkDestroySemaphore(vk_device, VkSemaphore(p_semaphore.id), VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE));
}

/******************/
/**** COMMANDS ****/
/******************/

// ----- QUEUE FAMILY -----

RDD::CommandQueueFamilyID RenderingDeviceDriverVulkan::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	// Pick the queue with the least amount of bits that can fulfill the requirements.
	VkQueueFlags picked_queue_flags = VK_QUEUE_FLAG_BITS_MAX_ENUM;
	uint32_t picked_family_index = UINT_MAX;
	for (uint32_t i = 0; i < queue_family_properties.size(); i++) {
		if (queue_families[i].is_empty()) {
			// Ignore empty queue families.
			continue;
		}

		if (p_surface != 0 && !context_driver->queue_family_supports_present(physical_device, i, p_surface)) {
			// Present is not an actual bit but something that must be queried manually.
			continue;
		}

		// Preferring a queue with less bits will get us closer to getting a queue that performs better for our requirements.
		// For example, dedicated compute and transfer queues are usually indicated as such.
		const VkQueueFlags option_queue_flags = queue_family_properties[i].queueFlags;
		const bool includes_all_bits = p_cmd_queue_family_bits.get_shared(option_queue_flags) == p_cmd_queue_family_bits;
		const bool prefer_less_bits = option_queue_flags < picked_queue_flags;
		if (includes_all_bits && prefer_less_bits) {
			picked_family_index = i;
			picked_queue_flags = option_queue_flags;
		}
	}

	if (picked_family_index >= queue_family_properties.size()) {
		return CommandQueueFamilyID();
	}

	// Since 0 is a valid index and we use 0 as the error case, we make the index start from 1 instead.
	return CommandQueueFamilyID(picked_family_index + 1);
}

// ----- QUEUE -----

RDD::CommandQueueID RenderingDeviceDriverVulkan::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	DEV_ASSERT(p_cmd_queue_family.id != 0);

	// Make a virtual queue on top of a real queue. Use the queue from the family with the least amount of virtual queues created.
	uint32_t family_index = p_cmd_queue_family.id - 1;
	TightLocalVector<Queue> &queue_family = queue_families[family_index];
	uint32_t picked_queue_index = UINT_MAX;
	uint32_t picked_virtual_count = UINT_MAX;
	for (uint32_t i = 0; i < queue_family.size(); i++) {
		if (queue_family[i].virtual_count < picked_virtual_count) {
			picked_queue_index = i;
			picked_virtual_count = queue_family[i].virtual_count;
		}
	}

	ERR_FAIL_COND_V_MSG(picked_queue_index >= queue_family.size(), CommandQueueID(), "Couldn't find a Vulkan command queue in the picked family.");

#if defined(SWAPPY_FRAME_PACING_ENABLED)
	if (swappy_frame_pacer_enable) {
		// Reuse the stored VkQueue handle; the Android Emulator's gfxstream driver returns a different one from each vkGetDeviceQueue() call.
		SwappyVk_setQueueFamilyIndex(vk_device, queue_family[picked_queue_index].queue, family_index);
	}
#endif

	// Create the virtual queue.
	CommandQueue *command_queue = memnew(CommandQueue);
	command_queue->queue_family = family_index;
	command_queue->queue_index = picked_queue_index;
	queue_family[picked_queue_index].virtual_count++;

	// If is was identified as the main queue and a hook is active, indicate it as such to the hook.
	if (p_identify_as_main_queue && (VulkanHooks::get_singleton() != nullptr)) {
		VulkanHooks::get_singleton()->set_direct_queue_family_and_index(family_index, picked_queue_index);
	}

	return CommandQueueID(command_queue);
}

Error RenderingDeviceDriverVulkan::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	ERR_FAIL_COND_V((p_wait_semaphores.size() > 0 && !p_wait_semaphores.ptr()) || (p_cmd_buffers.size() > 0 && !p_cmd_buffers.ptr()) || (p_cmd_semaphores.size() > 0 && !p_cmd_semaphores.ptr()) || (p_swap_chains.size() > 0 && !p_swap_chains.ptr()), ERR_INVALID_PARAMETER);
	const bool bounded_capture = bounded_native_capture_active();
	uint32_t native_fact_index = UINT32_MAX;
	if (bounded_capture) {
		// The fixed production profile never imports WSI calls. Refuse before
		// semaphore mutations, native-source creation or any actual queue call.
		if (p_swap_chains.size() || (p_cmd_buffers.size() && !native_fact_capacity_available())) {
			return ERR_PARAMETER_RANGE_ERROR;
		}
	} else {
		reset_queue_call_report();
	}
	DEV_ASSERT(p_cmd_queue.id != 0);

	VkResult err;
	CommandQueue *command_queue = (CommandQueue *)(p_cmd_queue.id);
	Queue &device_queue = queue_families[command_queue->queue_family][command_queue->queue_index];
	Fence *fence = (Fence *)(p_cmd_fence.id);
	if (fence != nullptr && fence->submission_serial == UINT64_MAX) {
		QueueCallReport report;
		report.error = ERR_UNAVAILABLE;
		if (!bounded_capture) {
			record_queue_call_report(report);
		}
		return ERR_UNAVAILABLE;
	}
	NativeCall *native = nullptr;
	if (p_cmd_buffers.size() > 0) {
		const Error prepared = _native_call_prepare(fence, device_queue.observation_index, native);
		if (prepared != OK) {
			QueueCallReport report;
			report.error = prepared;
			if (!bounded_capture) {
				record_queue_call_report(report);
			}
			return prepared;
		}
	}
	// The reservation precedes queue/semaphore mutations and VMA flushes. Any
	// pre-submit return disposes its unpublished source and keeps the serial burned.
	auto abort_unissued = [&](NativeCall *call) {
		if (call && call->submitting) {
			if (fence) {
				fence->native_call = nullptr;
			}
			_native_call_abort(call);
		}
	};
	std::unique_ptr<NativeCall, decltype(abort_unissued)> reservation(native, abort_unissued);
	VkFence vk_fence = native ? native->fence : VK_NULL_HANDLE;

	thread_local LocalVector<VkSemaphore> wait_semaphores;
	thread_local LocalVector<VkPipelineStageFlags> wait_semaphores_stages;
	wait_semaphores.clear();
	wait_semaphores_stages.clear();

	if (!command_queue->pending_semaphores_for_execute.is_empty()) {
		// Under split_compute_before_graphics, CB 0 runs pure compute/readback before graphics
		// and does not touch the swapchain framebuffer. Defer consuming the swapchain acquire
		// wait semaphore until the submission that actually renders to a swapchain framebuffer,
		// presents swapchains, signals the frame fence (final CB), or submits without CBs.
		bool consume_pending_semaphores = p_cmd_buffers.size() == 0 || p_swap_chains.size() > 0 || fence != nullptr;
		if (!consume_pending_semaphores) {
			for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
				const CommandBufferInfo *cb_info = (const CommandBufferInfo *)(p_cmd_buffers[i].id);
				if (cb_info->uses_swap_chain_framebuffer) {
					consume_pending_semaphores = true;
					break;
				}
			}
		}
		if (consume_pending_semaphores) {
			for (uint32_t i = 0; i < command_queue->pending_semaphores_for_execute.size(); i++) {
				VkSemaphore wait_semaphore = command_queue->image_semaphores[command_queue->pending_semaphores_for_execute[i]];
				wait_semaphores.push_back(wait_semaphore);
				wait_semaphores_stages.push_back(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
			}

			command_queue->pending_semaphores_for_execute.clear();
		}
	}

	VkPipelineStageFlags wait_stage_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	if (p_wait_semaphores.size() > 0 && p_cmd_buffers.size() > 0 && driver_workarounds.split_compute_before_graphics && !qualcomm_vk11_barrier_errata) {
		const VkQueueFlags queue_flags = queue_family_properties[command_queue->queue_family].queueFlags;
		if ((queue_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
			// Under split_compute_before_graphics on Adreno/Mali graphics+compute queues,
			// narrow wait stage from ALL_COMMANDS_BIT (which stalls the command processor at
			// TOP_OF_PIPE before CB-1 prefetch/setup) to the exact consumer stages.
			// DRAW_INDIRECT_BIT logically precedes all later graphics stages (including
			// EARLY/LATE_FRAGMENT_TESTS and COLOR_ATTACHMENT_OUTPUT) per Vulkan Spec 7.1.2,
			// while explicitly including vertex/fragment/compute/transfer (and RT if enabled)
			// satisfies all VUID-VkSubmitInfo-pWaitDstStageMask-* rules.
			wait_stage_mask = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
					VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
					VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
					VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
					VK_PIPELINE_STAGE_TRANSFER_BIT;
			if (acceleration_structure_capabilities.acceleration_structure_support) {
				wait_stage_mask |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
			}
			if (raytracing_capabilities.raytracing_pipeline_support) {
				wait_stage_mask |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
			}
		}
	}

	for (uint32_t i = 0; i < p_wait_semaphores.size(); i++) {
		wait_semaphores.push_back(VkSemaphore(p_wait_semaphores[i].id));
		wait_semaphores_stages.push_back(wait_stage_mask);
	}

	if (!pending_flushes.allocations.is_empty()) {
		// We must do this now, even if p_cmd_buffers is empty; because afterwards pending_flushes.allocations
		// could become dangling. We cannot delay this call for the next frame(s).
		err = vmaFlushAllocations(allocator, pending_flushes.allocations.size(),
				pending_flushes.allocations.ptr(), pending_flushes.offsets.ptr(),
				pending_flushes.sizes.ptr());
		pending_flushes.allocations.clear();
		pending_flushes.offsets.clear();
		pending_flushes.sizes.clear();
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, FAILED, vformat("Couldn't flush Vulkan memory allocations (VkResult error %d).", err));
	}

	if (p_cmd_buffers.size() > 0) {
		QueueCallReport report;
		if (!bounded_capture) {
			report.calls.reserve(1 + p_swap_chains.size());
		}
		report.issued = true;
		report.present_attempted = p_swap_chains.size() > 0;
		thread_local LocalVector<VkCommandBuffer> command_buffers;
		thread_local LocalVector<VkSemaphore> present_semaphores;
		thread_local LocalVector<VkSemaphore> signal_semaphores;
		command_buffers.clear();
		present_semaphores.clear();
		signal_semaphores.clear();

		LocalVector<PendingWaveCompletion> submitted_waves;
		for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
			CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffers[i].id);
			command_buffers.push_back(command_buffer->vk_command_buffer);
			if (!command_buffer->pending_wave_completions.is_empty()) {
				for (uint32_t w = 0; w < command_buffer->pending_wave_completions.size(); ++w) {
					submitted_waves.push_back(command_buffer->pending_wave_completions[w]);
				}
				command_buffer->pending_wave_completions.clear();
			}
		}

		for (uint32_t i = 0; i < p_cmd_semaphores.size(); i++) {
			signal_semaphores.push_back(VkSemaphore(p_cmd_semaphores[i].id));
		}

		for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
			const SwapChain *swap_chain = (const SwapChain *)(p_swap_chains[i].id);
			VkSemaphore semaphore = swap_chain->present_semaphores[swap_chain->image_index];
			present_semaphores.push_back(semaphore);
			signal_semaphores.push_back(semaphore);
		}

		VkSubmitInfo submit_info = {};
		submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit_info.waitSemaphoreCount = wait_semaphores.size();
		submit_info.pWaitSemaphores = wait_semaphores.ptr();
		submit_info.pWaitDstStageMask = wait_semaphores_stages.ptr();
		submit_info.commandBufferCount = command_buffers.size();
		submit_info.pCommandBuffers = command_buffers.ptr();
		submit_info.signalSemaphoreCount = signal_semaphores.size();
		submit_info.pSignalSemaphores = signal_semaphores.ptr();

		const uint64_t admitted_serial = native->serial;
		const Error admission = admit_native_source(admitted_serial);
		if (admission != OK) {
			if (!submitted_waves.is_empty()) {
				_dispatch_wave_completions(submitted_waves, false);
			}
			report.issued = false;
			report.error = admission;
			if (!bounded_capture) {
				record_queue_call_report(report);
			}
			return admission;
		}
		if (bounded_capture && !claim_native_fact(native_fact_index)) {
			cancel_native_sources(&admitted_serial, 1);
			if (!submitted_waves.is_empty()) {
				_dispatch_wave_completions(submitted_waves, false);
			}
			return ERR_PARAMETER_RANGE_ERROR;
		}
		device_queue.submit_mutex.lock();
		reservation.release(); // From this actual call onward a failed prefix is retained.
		report.native_issue_count = 1;
		err = vkQueueSubmit(device_queue.queue, 1, &submit_info, vk_fence);
		device_queue.submit_mutex.unlock();
#ifdef TESTS_ENABLED
		// Fault-injection control only: real work was submitted successfully,
		// then report an uncertain outcome to exercise conservative retention.
		// This does not simulate physical device loss or grant completion.
		if (err == VK_SUCCESS && test_fence_fault_phase == 4) {
			test_submit_fault_applied = true;
			err = test_fence_fault_result;
		}
#endif
		LocalVector<PendingWaveCompletion> failed_waves;
		{
			MutexLock lock(native_call_mutex);
			native->submit_result.store(int32_t(err), std::memory_order_release);
			if (err == VK_SUCCESS) {
				if (!submitted_waves.is_empty()) {
					const uint32_t added = submitted_waves.size();
					native->wave_completions = std::move(submitted_waves);
					pending_wave_completion_count.fetch_add(added, std::memory_order_release);
				}
			} else if (!submitted_waves.is_empty()) {
				failed_waves = std::move(submitted_waves);
			}
			native->submitting = false;
		}
		if (!failed_waves.is_empty()) {
			_dispatch_wave_completions(failed_waves, false);
		}
		report.native_code = static_cast<int64_t>(err);
		report.error = err == VK_SUCCESS ? OK : FAILED;
		if (fence != nullptr && err == VK_SUCCESS) {
			fence->submission_serial++;
			fence->armed = true;
			fence->observed = false;
			report.submission_serial = fence->submission_serial;
		}
		NativeCallFact fact;
		fact.serial = native->serial;
		fact.queue_index = native->queue;
		fact.issue = err == VK_SUCCESS ? IssueFact::KnownAccepted : IssueFact::IssuedUnknown;
		fact.native_code = static_cast<int64_t>(err);
		fact.error = err == VK_SUCCESS ? OK : FAILED;
		fact.completion = CompletionCapability::Fence;
		fact.completion_serial = native->serial;
		fact.present = p_swap_chains.size() > 0;
		if (bounded_capture) {
			finish_native_fact(native_fact_index, fact, report.submission_serial);
		} else {
			report.calls.push_back(fact);
		}
		if (!bounded_capture) {
			record_queue_call_report(report);
		}

		if (err == VK_ERROR_DEVICE_LOST) {
			print_lost_device_info();
			CRASH_NOW_MSG("Vulkan device was lost. This could be due to a driver issue, a hardware issue, or the driver resetting itself because it was unresponsive for too long (TDR).");
		}
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, FAILED, vformat("Couldn't submit to Vulkan queue (VkResult error %d).", err));

		if (fence != nullptr && !command_queue->pending_semaphores_for_fence.is_empty()) {
			fence->queue_signaled_from = command_queue;

			// Indicate to the fence that it should release the semaphores that were waited on this submission the next time the fence is waited on.
			for (uint32_t i = 0; i < command_queue->pending_semaphores_for_fence.size(); i++) {
				command_queue->image_semaphores_for_fences.push_back({ fence, command_queue->pending_semaphores_for_fence[i] });
			}

			command_queue->pending_semaphores_for_fence.clear();
		}

		if (!present_semaphores.is_empty()) {
			// If command buffers were executed, swap chains must wait on the present semaphore used by the command queue.
			wait_semaphores = present_semaphores;
		}
	}

	if (p_swap_chains.size() > 0) {
		thread_local LocalVector<VkSwapchainKHR> swapchains;
		thread_local LocalVector<uint32_t> image_indices;
		thread_local LocalVector<VkResult> results;
		swapchains.clear();
		image_indices.clear();

		for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
			SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
			swapchains.push_back(swap_chain->vk_swapchain);
			DEV_ASSERT(swap_chain->image_index < swap_chain->images.size());
			image_indices.push_back(swap_chain->image_index);
		}

		results.resize(swapchains.size());
		for (uint32_t i = 0; i < results.size(); i++) {
			results[i] = VK_RESULT_MAX_ENUM;
		}

		VkPresentInfoKHR present_info = {};
		present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		present_info.waitSemaphoreCount = wait_semaphores.size();
		present_info.pWaitSemaphores = wait_semaphores.ptr();
		present_info.swapchainCount = swapchains.size();
		present_info.pSwapchains = swapchains.ptr();
		present_info.pImageIndices = image_indices.ptr();
		present_info.pResults = results.ptr();

		device_queue.submit_mutex.lock();
#ifdef ANDROID_ENABLED
		const int64_t present_wait_t0 = _android_monotonic_time_ns();
#endif
#if defined(SWAPPY_FRAME_PACING_ENABLED)
		if (swappy_frame_pacer_enable) {
			err = SwappyVk_queuePresent(device_queue.queue, &present_info);
		} else {
			err = device_functions.QueuePresentKHR(device_queue.queue, &present_info);
		}
#else
		err = device_functions.QueuePresentKHR(device_queue.queue, &present_info);
#endif
#ifdef ANDROID_ENABLED
		if (present_wait_t0 > 0) {
			const int64_t present_wait_t1 = _android_monotonic_time_ns();
			if (present_wait_t1 > present_wait_t0) {
				android_frame_vsync_wait_ns.fetch_add(static_cast<uint64_t>(present_wait_t1 - present_wait_t0), std::memory_order_relaxed);
			}
		}
#endif

		device_queue.submit_mutex.unlock();

		// Set the index to an invalid value. If any of the swap chains returned out of date, indicate it should be resized the next time it's acquired.
		bool any_result_is_out_of_date = false;
		for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
			SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
			swap_chain->image_index = UINT_MAX;
			const VkResult item_result = (results[i] == VK_RESULT_MAX_ENUM) ? err : results[i];
			if (item_result == VK_ERROR_OUT_OF_DATE_KHR || item_result == VK_ERROR_SURFACE_LOST_KHR) {
				context_driver->surface_set_needs_resize(swap_chain->surface, true);
				any_result_is_out_of_date = true;
			}
			NativeCallFact present_fact;
			present_fact.issue = (item_result == VK_SUCCESS || item_result == VK_SUBOPTIMAL_KHR) ? IssueFact::KnownAccepted : IssueFact::NotIssued;
			present_fact.native_code = static_cast<int64_t>(item_result);
			present_fact.error = (item_result == VK_SUCCESS || item_result == VK_SUBOPTIMAL_KHR) ? OK : FAILED;
			present_fact.present = true;
			present_fact.presentation_only = true;
			if (QueueCallReport *active_report = get_active_queue_call_report()) {
				active_report->calls.push_back(present_fact);
			}
		}

		if (any_result_is_out_of_date || err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_ERROR_SURFACE_LOST_KHR) {
			// It is possible for presentation to fail with out of date / surface lost while acquire and
			// vkQueueSubmit already succeeded (e.g. Android backgrounding / OS surface teardown).
			// Mark every presented surface as needing resize and return OK so RenderingDevice keeps
			// frames[frame].fence_signaled intact instead of permanently latching frame_issue_error.
			if (!any_result_is_out_of_date) {
				for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
					SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
					context_driver->surface_set_needs_resize(swap_chain->surface, true);
				}
			}
			return OK;
		}

		// Handling VK_SUBOPTIMAL_KHR the same as VK_SUCCESS is completely intentional.
		//
		// Godot does not currently support native rotation in Android when creating the swap chain. It intentionally uses
		// VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR instead of the current transform bits available in the surface capabilities.
		// Choosing the transform that leads to optimal presentation leads to distortion that makes the application unusable,
		// as the rotation of all the content is not handled at the moment.
		//
		// VK_SUBOPTIMAL_KHR is accepted as a successful case even if it's not the most efficient solution to work around this
		// problem. This behavior should not be changed unless the swap chain recreation uses the current transform bits, as
		// it'll lead to very low performance in Android by entering an endless loop where it'll always resize the swap chain
		// every frame.

		ERR_FAIL_COND_V_MSG(
				err != VK_SUCCESS && err != VK_SUBOPTIMAL_KHR,
				FAILED,
				"Couldn't present to Vulkan queue (VkResult error " + get_vulkan_result(err) + ").");
	}

	return OK;
}

void RenderingDeviceDriverVulkan::command_queue_free(CommandQueueID p_cmd_queue) {
	DEV_ASSERT(p_cmd_queue);

	CommandQueue *command_queue = (CommandQueue *)(p_cmd_queue.id);

	// Erase all the semaphores used for image acquisition.
	for (VkSemaphore semaphore : command_queue->image_semaphores) {
		vkDestroySemaphore(vk_device, semaphore, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE));
	}

	// Retrieve the queue family corresponding to the virtual queue.
	DEV_ASSERT(command_queue->queue_family < queue_families.size());
	TightLocalVector<Queue> &queue_family = queue_families[command_queue->queue_family];

	// Decrease the virtual queue count.
	DEV_ASSERT(command_queue->queue_index < queue_family.size());
	DEV_ASSERT(queue_family[command_queue->queue_index].virtual_count > 0);
	queue_family[command_queue->queue_index].virtual_count--;

	// Destroy the virtual queue structure.
	memdelete(command_queue);
}

// ----- POOL -----

RDD::CommandPoolID RenderingDeviceDriverVulkan::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	DEV_ASSERT(p_cmd_queue_family.id != 0);

	uint32_t family_index = p_cmd_queue_family.id - 1;
	VkCommandPoolCreateInfo cmd_pool_info = {};
	cmd_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	cmd_pool_info.queueFamilyIndex = family_index;

	if (!command_pool_reset_enabled) {
		cmd_pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	}

	VkCommandPool vk_command_pool = VK_NULL_HANDLE;
	VkResult res = vkCreateCommandPool(vk_device, &cmd_pool_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_COMMAND_POOL), &vk_command_pool);
	ERR_FAIL_COND_V_MSG(res, CommandPoolID(), vformat("Couldn't create Vulkan command pool (VkResult error %d).", res));

	CommandPool *command_pool = memnew(CommandPool);
	command_pool->vk_command_pool = vk_command_pool;
	command_pool->buffer_type = p_cmd_buffer_type;
	return CommandPoolID(command_pool);
}

bool RenderingDeviceDriverVulkan::command_pool_reset(CommandPoolID p_cmd_pool) {
	DEV_ASSERT(p_cmd_pool);

	CommandPool *command_pool = (CommandPool *)(p_cmd_pool.id);
	for (CommandBufferInfo *command_buffer : command_pool->command_buffers_created) {
		command_buffer->needs_bda_host_read_barrier = false;
		command_buffer->uses_swap_chain_framebuffer = false;
		if (!command_buffer->pending_wave_completions.is_empty()) {
			LocalVector<PendingWaveCompletion> aborted = std::move(command_buffer->pending_wave_completions);
			_dispatch_wave_completions(aborted, false);
		}
	}
	VkResult err = vkResetCommandPool(vk_device, command_pool->vk_command_pool, 0);
	ERR_FAIL_COND_V_MSG(err, false, vformat("Couldn't reset Vulkan command pool (VkResult error %d).", err));

	command_pool->bda_scratch_offset = 0;
	for (uint32_t i = 0; i < command_pool->bda_retired_scratch_buffers.size(); ++i) {
		CommandPool::RetiredBdaScratch &retired = command_pool->bda_retired_scratch_buffers[i];
		if (retired.buffer.id != 0) {
			if (retired.mapped != nullptr) {
				buffer_unmap(retired.buffer);
			}
			buffer_free(retired.buffer);
		}
	}
	command_pool->bda_retired_scratch_buffers.clear();
	command_pool->bda_retired_scratch_bytes = 0;

	return true;
}

void RenderingDeviceDriverVulkan::command_pool_free(CommandPoolID p_cmd_pool) {
	DEV_ASSERT(p_cmd_pool);

	CommandPool *command_pool = (CommandPool *)(p_cmd_pool.id);
	for (CommandBufferInfo *command_buffer : command_pool->command_buffers_created) {
		if (!command_buffer->pending_wave_completions.is_empty()) {
			LocalVector<PendingWaveCompletion> aborted = std::move(command_buffer->pending_wave_completions);
			_dispatch_wave_completions(aborted, false);
		}
		VersatileResource::free(resources_allocator, command_buffer);
	}
	for (uint32_t i = 0; i < command_pool->bda_retired_scratch_buffers.size(); ++i) {
		CommandPool::RetiredBdaScratch &retired = command_pool->bda_retired_scratch_buffers[i];
		if (retired.buffer.id != 0) {
			if (retired.mapped != nullptr) {
				buffer_unmap(retired.buffer);
			}
			buffer_free(retired.buffer);
		}
	}
	command_pool->bda_retired_scratch_buffers.clear();
	command_pool->bda_retired_scratch_bytes = 0;
	if (command_pool->bda_scratch_buffer.id != 0) {
		if (command_pool->bda_scratch_mapped != nullptr) {
			buffer_unmap(command_pool->bda_scratch_buffer);
			command_pool->bda_scratch_mapped = nullptr;
		}
		buffer_free(command_pool->bda_scratch_buffer);
		command_pool->bda_scratch_buffer = BufferID();
		command_pool->bda_scratch_address = 0;
		command_pool->bda_scratch_capacity = 0;
		command_pool->bda_scratch_offset = 0;
	}

	vkDestroyCommandPool(vk_device, command_pool->vk_command_pool, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_COMMAND_POOL));
	memdelete(command_pool);
}

// ----- BUFFER -----

RDD::CommandBufferID RenderingDeviceDriverVulkan::command_buffer_create(CommandPoolID p_cmd_pool) {
	DEV_ASSERT(p_cmd_pool);

	CommandPool *command_pool = (CommandPool *)(p_cmd_pool.id);
	VkCommandBufferAllocateInfo cmd_buf_info = {};
	cmd_buf_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	cmd_buf_info.commandPool = command_pool->vk_command_pool;
	cmd_buf_info.commandBufferCount = 1;

	if (command_pool->buffer_type == COMMAND_BUFFER_TYPE_SECONDARY) {
		cmd_buf_info.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
	} else {
		cmd_buf_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	}

	VkCommandBuffer vk_command_buffer = VK_NULL_HANDLE;
	VkResult err = vkAllocateCommandBuffers(vk_device, &cmd_buf_info, &vk_command_buffer);
	ERR_FAIL_COND_V_MSG(err, CommandBufferID(), vformat("Couldn't allocate Vulkan command buffer (VkResult error %d).", err));

	CommandBufferInfo *command_buffer = VersatileResource::allocate<CommandBufferInfo>(resources_allocator);
	command_buffer->vk_command_buffer = vk_command_buffer;
	command_buffer->owner_pool = command_pool;
	command_pool->command_buffers_created.push_back(command_buffer);
	return CommandBufferID(command_buffer);
}

bool RenderingDeviceDriverVulkan::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	command_buffer->reset_compute_bind_cache();
	command_buffer->needs_bda_host_read_barrier = false;
	command_buffer->uses_swap_chain_framebuffer = false;
	if (!command_buffer->pending_wave_completions.is_empty()) {
		LocalVector<PendingWaveCompletion> aborted = std::move(command_buffer->pending_wave_completions);
		_dispatch_wave_completions(aborted, false);
	}

	VkCommandBufferBeginInfo cmd_buf_begin_info = {};
	cmd_buf_begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	cmd_buf_begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	VkResult err = vkBeginCommandBuffer(command_buffer->vk_command_buffer, &cmd_buf_begin_info);
	ERR_FAIL_COND_V_MSG(err, false, vformat("Couldn't begin Vulkan command buffer (VkResult error %d).", err));

	return true;
}

bool RenderingDeviceDriverVulkan::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	Framebuffer *framebuffer = (Framebuffer *)(p_framebuffer.id);
	RenderPassInfo *render_pass = (RenderPassInfo *)(p_render_pass.id);
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	command_buffer->needs_bda_host_read_barrier = false;
	command_buffer->uses_swap_chain_framebuffer = false;

	VkCommandBufferInheritanceInfo inheritance_info = {};
	inheritance_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
	inheritance_info.renderPass = render_pass->vk_render_pass;
	inheritance_info.subpass = p_subpass;
	inheritance_info.framebuffer = framebuffer->vk_framebuffer;

	VkCommandBufferBeginInfo cmd_buf_begin_info = {};
	cmd_buf_begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	cmd_buf_begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
	cmd_buf_begin_info.pInheritanceInfo = &inheritance_info;

	VkResult err = vkBeginCommandBuffer(command_buffer->vk_command_buffer, &cmd_buf_begin_info);
	ERR_FAIL_COND_V_MSG(err, false, vformat("Couldn't begin Vulkan command buffer (VkResult error %d).", err));

	return true;
}

void RenderingDeviceDriverVulkan::command_buffer_end(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	// Vulkan spec 7.9: flush compute shader and transfer fallback writes to HOST_VISIBLE
	// readback buffers once at command-buffer end instead of stalling mid-frame between waves.
	if (command_buffer->needs_bda_host_read_barrier) {
		VkMemoryBarrier host_mb = {};
		host_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		host_mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		host_mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_HOST_BIT,
				0, 1, &host_mb, 0, nullptr, 0, nullptr);
		command_buffer->needs_bda_host_read_barrier = false;
	}
	vkEndCommandBuffer(command_buffer->vk_command_buffer);
}

void RenderingDeviceDriverVulkan::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	ERR_FAIL_COND(p_secondary_cmd_buffers.size() > 0 && !p_secondary_cmd_buffers.ptr());
	thread_local LocalVector<VkCommandBuffer> secondary_command_buffers;
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	secondary_command_buffers.resize(p_secondary_cmd_buffers.size());
	for (uint32_t i = 0; i < p_secondary_cmd_buffers.size(); i++) {
		CommandBufferInfo *secondary_command_buffer = (CommandBufferInfo *)(p_secondary_cmd_buffers[i].id);
		secondary_command_buffers[i] = secondary_command_buffer->vk_command_buffer;
	}

	vkCmdExecuteCommands(command_buffer->vk_command_buffer, p_secondary_cmd_buffers.size(), secondary_command_buffers.ptr());
	command_buffer->reset_compute_bind_cache();
}

/********************/
/**** SWAP CHAIN ****/
/********************/

struct FormatCandidate {
	VkFormat format;
	VkColorSpaceKHR colorspace;
	RDD::ColorSpace rdd_colorspace;
};

void RenderingDeviceDriverVulkan::_apply_swap_chain_hdr_metadata(SwapChain *p_swap_chain) {
	if (p_swap_chain->rdd_color_space != COLOR_SPACE_REC2020_PQ || !enabled_device_extension_names.has(VK_EXT_HDR_METADATA_EXTENSION_NAME)) {
		return;
	}
	const float peak_nits = MAX(context_driver->surface_get_hdr_output_max_luminance(p_swap_chain->surface), 100.0f);
	const float paper_white = MAX(context_driver->surface_get_hdr_output_reference_luminance(p_swap_chain->surface), 80.0f);
	if (Math::is_equal_approx(peak_nits, p_swap_chain->hdr_meta_peak_nits) && Math::is_equal_approx(paper_white, p_swap_chain->hdr_meta_paper_white_nits)) {
		return;
	}
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (functions.GetDeviceProcAddr == nullptr) {
		return;
	}
	auto set_metadata = PFN_vkSetHdrMetadataEXT(functions.GetDeviceProcAddr(vk_device, "vkSetHdrMetadataEXT"));
	if (!set_metadata) {
		return;
	}
	VkHdrMetadataEXT hdr_metadata{};
	hdr_metadata.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
	hdr_metadata.displayPrimaryRed = { 0.708f, 0.292f };
	hdr_metadata.displayPrimaryGreen = { 0.170f, 0.797f };
	hdr_metadata.displayPrimaryBlue = { 0.131f, 0.046f };
	hdr_metadata.whitePoint = { 0.3127f, 0.3290f };
	hdr_metadata.maxLuminance = peak_nits;
	hdr_metadata.minLuminance = 0.005f;
	hdr_metadata.maxContentLightLevel = peak_nits;
	hdr_metadata.maxFrameAverageLightLevel = CLAMP(paper_white * 2.0f, 80.0f, peak_nits);
	set_metadata(vk_device, 1, &p_swap_chain->vk_swapchain, &hdr_metadata);
	p_swap_chain->hdr_meta_peak_nits = peak_nits;
	p_swap_chain->hdr_meta_paper_white_nits = paper_white;
}

// Retrieve surface formats in a single Vulkan call when <= 128 formats exist (Android 15+ AOSP
// surfaces report >32 formats, so pre-sizing to 128 avoids VK_INCOMPLETE fallbacks and halves
// redundant AOSP Gralloc4 format probes).
static bool _query_vulkan_surface_formats(const RenderingContextDriverVulkan::Functions &p_functions, VkPhysicalDevice p_physical_device, VkSurfaceKHR p_vk_surface, TightLocalVector<VkSurfaceFormatKHR> &r_formats) {
	constexpr uint32_t kInitialSurfaceFormatCapacity = 128;
	uint32_t format_count = kInitialSurfaceFormatCapacity;
	r_formats.resize(format_count);
	VkResult err = p_functions.GetPhysicalDeviceSurfaceFormatsKHR(p_physical_device, p_vk_surface, &format_count, r_formats.ptr());
	if (err == VK_INCOMPLETE) {
		format_count = 0;
		// Loop until we get the full format list. This shouldn't have to loop more than twice on most systems.
		while (true) {
			err = p_functions.GetPhysicalDeviceSurfaceFormatsKHR(p_physical_device, p_vk_surface, &format_count, nullptr);
			ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, false, vformat("Couldn't retrieve Vulkan surface formats (VkResult error %d).", err));

			r_formats.resize(format_count);
			err = p_functions.GetPhysicalDeviceSurfaceFormatsKHR(p_physical_device, p_vk_surface, &format_count, r_formats.ptr());
			if (err == VK_SUCCESS) {
				break;
			}

			ERR_FAIL_COND_V_MSG(err != VK_INCOMPLETE, false, vformat("Couldn't retrieve Vulkan surface formats (VkResult error %d).", err));
		}
	} else {
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, false, vformat("Couldn't retrieve Vulkan surface formats (VkResult error %d).", err));
	}
	r_formats.resize(format_count);
	return true;
}

bool RenderingDeviceDriverVulkan::_determine_swap_chain_format(RenderingContextDriver::SurfaceID p_surface, VkFormat &r_format, VkColorSpaceKHR &r_color_space, RDD::ColorSpace &r_rdd_color_space, bool p_force_sdr) {
	DEV_ASSERT(p_surface != 0);

	RenderingContextDriverVulkan::Surface *surface = (RenderingContextDriverVulkan::Surface *)(p_surface);
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();

	TightLocalVector<VkSurfaceFormatKHR> formats;
	if (!_query_vulkan_surface_formats(functions, physical_device, surface->vk_surface, formats)) {
		return false;
	}
	const uint32_t format_count = formats.size();

	// If the format list includes just one entry of VK_FORMAT_UNDEFINED, the surface has no preferred format.
	if (format_count == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
		r_format = VK_FORMAT_B8G8R8A8_UNORM;
		r_color_space = formats[0].colorSpace;
		r_rdd_color_space = COLOR_SPACE_REC709_NONLINEAR_SRGB;
		return r_color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	}

	bool colorspace_supported = context_driver->is_colorspace_supported();
	bool hdr_output_requested = !p_force_sdr && context_driver->surface_get_hdr_output_enabled(p_surface);

	// Determine which formats to prefer based on the requested capabilities.
	FixedVector<FormatCandidate, 10> preferred_formats;
	if (hdr_output_requested) {
		// Our preferred HDR format is 16-bit float + extended linear.
		if (context_driver->is_colorspace_externally_managed()) {
			// When the colorspace is managed externally to the driver we need to disable its color management.
			// The colorspace which disables color management is VK_COLOR_SPACE_PASS_THROUGH_EXT.
			preferred_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_PASS_THROUGH_EXT, COLOR_SPACE_REC709_LINEAR });

			// SRGB_NONLINEAR_KHR is required for some NVIDIA drivers that support HDR output but do not support PASS_THROUGH_EXT.
			preferred_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, COLOR_SPACE_REC709_LINEAR });
		} else if (colorspace_supported) {
#ifndef ANDROID_ENABLED
			preferred_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT, COLOR_SPACE_REC709_LINEAR });
#endif
			preferred_formats.push_back({ VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, COLOR_SPACE_REC2020_PQ });
			preferred_formats.push_back({ VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, COLOR_SPACE_REC2020_PQ });
		}
	}

	// Some drivers may use wp-color-management even when performing SDR.
	// https://github.com/godotengine/godot/pull/102987#discussion_r2913373482
	if (context_driver->is_colorspace_externally_managed()) {
		preferred_formats.push_back({ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_PASS_THROUGH_EXT, COLOR_SPACE_REC709_NONLINEAR_SRGB });
		preferred_formats.push_back({ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_PASS_THROUGH_EXT, COLOR_SPACE_REC709_NONLINEAR_SRGB });
	}

	if (!p_force_sdr && colorspace_supported && !hdr_output_requested) {
		preferred_formats.push_back({ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT, COLOR_SPACE_DISPLAY_P3_SRGB });
	}
	// These formats are always considered for SDR.
	preferred_formats.push_back({ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, COLOR_SPACE_REC709_NONLINEAR_SRGB });
	preferred_formats.push_back({ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, COLOR_SPACE_REC709_NONLINEAR_SRGB });

	bool found = false;
	for (const FormatCandidate &candidate : preferred_formats) {
		for (uint32_t i = 0; i < format_count; i++) {
			if (formats[i].format == candidate.format && formats[i].colorSpace == candidate.colorspace) {
				r_format = formats[i].format;
				r_color_space = formats[i].colorSpace;
				r_rdd_color_space = candidate.rdd_colorspace;
				found = true;
				break;
			}
		}

		if (found) {
			break;
		}
	}

	// Warnings for when HDR capabilities are requested but not found.
	if (hdr_output_requested) {
		if (!colorspace_supported && !context_driver->is_colorspace_externally_managed()) {
			WARN_PRINT("HDR output requested but the vulkan driver does not support VK_EXT_swapchain_colorspace, falling back to SDR.");
		}

		if (r_rdd_color_space == COLOR_SPACE_REC709_NONLINEAR_SRGB) {
			WARN_PRINT("HDR output requested but no HDR compatible format was found, falling back to SDR.");
		}
	}

	return found;
}

void RenderingDeviceDriverVulkan::_swap_chain_release(SwapChain *swap_chain) {
	// Destroy views and framebuffers associated to the swapchain's images.
	for (FramebufferID framebuffer : swap_chain->framebuffers) {
		framebuffer_free(framebuffer);
	}

	for (VkImageView view : swap_chain->image_views) {
		vkDestroyImageView(vk_device, view, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW));
	}

	swap_chain->format = VK_FORMAT_UNDEFINED;
	swap_chain->color_space = VK_COLOR_SPACE_MAX_ENUM_KHR;
	swap_chain->rdd_color_space = COLOR_SPACE_MAX;
	swap_chain->image_index = UINT_MAX;
	swap_chain->images.clear();
	swap_chain->image_views.clear();
	swap_chain->framebuffers.clear();

	if (swap_chain->vk_swapchain != VK_NULL_HANDLE) {
#if defined(SWAPPY_FRAME_PACING_ENABLED)
		if (swappy_frame_pacer_enable) {
			// Swappy has a bug where the ANativeWindow will be leaked if we call
			// SwappyVk_destroySwapchain, so we must release it by hand.
			SwappyVk_setWindow(vk_device, swap_chain->vk_swapchain, nullptr);
			SwappyVk_destroySwapchain(vk_device, swap_chain->vk_swapchain);
		}
#endif
		device_functions.DestroySwapchainKHR(vk_device, swap_chain->vk_swapchain, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SWAPCHAIN_KHR));
		swap_chain->vk_swapchain = VK_NULL_HANDLE;
	}

	if (swap_chain->render_pass.id != 0) {
		render_pass_free(swap_chain->render_pass);
		swap_chain->render_pass = RenderPassID();
	}

	if (swap_chain->render_pass_dont_care.id != 0) {
		render_pass_free(swap_chain->render_pass_dont_care);
		swap_chain->render_pass_dont_care = RenderPassID();
	}

	for (uint32_t i = 0; i < swap_chain->command_queues_acquired.size(); i++) {
		_recreate_image_semaphore(swap_chain->command_queues_acquired[i], swap_chain->command_queues_acquired_semaphores[i], false);
	}

	swap_chain->command_queues_acquired.clear();
	swap_chain->command_queues_acquired_semaphores.clear();

	for (VkSemaphore semaphore : swap_chain->present_semaphores) {
		vkDestroySemaphore(vk_device, semaphore, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE));
	}

	swap_chain->present_semaphores.clear();
}

RenderingDeviceDriver::SwapChainID RenderingDeviceDriverVulkan::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	DEV_ASSERT(p_surface != 0);

	// Create an empty swap chain until it is resized.
	SwapChain *swap_chain = memnew(SwapChain);
	swap_chain->surface = p_surface;
	return SwapChainID(swap_chain);
}

Error RenderingDeviceDriverVulkan::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	DEV_ASSERT(p_cmd_queue.id != 0);
	DEV_ASSERT(p_swap_chain.id != 0);

	CommandQueue *command_queue = (CommandQueue *)(p_cmd_queue.id);
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	const bool first_create = (swap_chain->vk_swapchain == VK_NULL_HANDLE);

	// Retire the old swapchain via VkSwapchainCreateInfoKHR::oldSwapchain when safe
	// (avoids SurfaceFlinger buffer-queue detach/reattach stalls on Android resize/rotation).
	VkSwapchainKHR old_vk_swapchain = VK_NULL_HANDLE;
#if defined(SWAPPY_FRAME_PACING_ENABLED)
	const bool retain_old_swapchain = !swappy_frame_pacer_enable;
#else
	constexpr bool retain_old_swapchain = true;
#endif
	if (retain_old_swapchain && swap_chain->vk_swapchain != VK_NULL_HANDLE) {
		old_vk_swapchain = swap_chain->vk_swapchain;
		swap_chain->vk_swapchain = VK_NULL_HANDLE;
	}
	struct OldSwapchainGuard {
		VkDevice dev = VK_NULL_HANDLE;
		PFN_vkDestroySwapchainKHR destroy_fn = nullptr;
		VkSwapchainKHR *handle = nullptr;
		~OldSwapchainGuard() {
			if (handle && *handle != VK_NULL_HANDLE && destroy_fn) {
				destroy_fn(dev, *handle, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SWAPCHAIN_KHR));
				*handle = VK_NULL_HANDLE;
			}
		}
	} old_swapchain_guard{ vk_device, device_functions.DestroySwapchainKHR, &old_vk_swapchain };

	// Leave failed or partial recreations pending until all attachments are ready.
	context_driver->surface_set_needs_resize(swap_chain->surface, true);
	_swap_chain_release(swap_chain);

	// Validate if the command queue being used supports creating the swap chain for this surface.
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (!context_driver->queue_family_supports_present(physical_device, command_queue->queue_family, swap_chain->surface)) {
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Surface is not supported by device. Did the GPU go offline? Was the window created on another monitor? Check"
										"previous errors and try launching with --gpu-validation.");
	}

	// Retrieve the surface's capabilities.
	RenderingContextDriverVulkan::Surface *surface = (RenderingContextDriverVulkan::Surface *)(swap_chain->surface);
	VkSurfaceCapabilitiesKHR surface_capabilities = {};
	VkResult err = functions.GetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface->vk_surface, &surface_capabilities);
	if (err == VK_ERROR_SURFACE_LOST_KHR) {
		return ERR_SKIP;
	}
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan surface capabilities (VkResult error %d).", err));

	const bool is_rotated_90_or_270 =
			(surface_capabilities.currentTransform & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) ||
			(surface_capabilities.currentTransform & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
	VkExtent2D extent;
	if (surface_capabilities.currentExtent.width == 0xFFFFFFFF) {
		// The current extent is undefined; clamp surface->width/height and only swap
		// on first_create so repeated resizes do not ping-pong.
		extent.width = CLAMP(surface->width, surface_capabilities.minImageExtent.width, surface_capabilities.maxImageExtent.width);
		extent.height = CLAMP(surface->height, surface_capabilities.minImageExtent.height, surface_capabilities.maxImageExtent.height);
		if (first_create && is_rotated_90_or_270) {
			SWAP(extent.width, extent.height);
		}
		surface->width = extent.width;
		surface->height = extent.height;
	} else {
		// GetPhysicalDeviceSurfaceCapabilitiesKHR always returns fresh display-oriented
		// currentExtent on every resize (including Android rotation / resume), so swap
		// whenever currentTransform is 90/270 degrees, not only on first_create.
		extent = surface_capabilities.currentExtent;
		if (is_rotated_90_or_270) {
			SWAP(extent.width, extent.height);
		}
		surface->width = extent.width;
		surface->height = extent.height;
	}

	if (surface->width == 0 || surface->height == 0) {
		// The surface doesn't have valid dimensions, so we can't create a swap chain.
		return ERR_SKIP;
	}

	// Find what present modes are supported.
	TightLocalVector<VkPresentModeKHR> present_modes;
	uint32_t present_modes_count = 0;
	err = functions.GetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface->vk_surface, &present_modes_count, nullptr);
	if (err == VK_ERROR_SURFACE_LOST_KHR) {
		return ERR_SKIP;
	}
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan surface present modes (VkResult error %d).", err));

	present_modes.resize(present_modes_count);
	err = functions.GetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface->vk_surface, &present_modes_count, present_modes.ptr());
	if (err == VK_ERROR_SURFACE_LOST_KHR) {
		return ERR_SKIP;
	}
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan surface present modes (VkResult error %d).", err));

	// Choose the present mode based on the display server setting.
	VkPresentModeKHR present_mode = VkPresentModeKHR::VK_PRESENT_MODE_FIFO_KHR;
	String present_mode_name = "Enabled";
	switch (surface->vsync_mode) {
		case DisplayServerEnums::VSYNC_MAILBOX:
			present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
			present_mode_name = "Mailbox";
			break;
		case DisplayServerEnums::VSYNC_ADAPTIVE:
			present_mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
			present_mode_name = "Adaptive";
			break;
		case DisplayServerEnums::VSYNC_ENABLED:
			present_mode = VK_PRESENT_MODE_FIFO_KHR;
			present_mode_name = "Enabled";
			break;
		case DisplayServerEnums::VSYNC_DISABLED:
			present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
			present_mode_name = "Disabled";
			break;
	}

#ifdef ANDROID_ENABLED
	// Reno13 Pro repeatedly invalidates the FIFO swapchain on buffer acquisition.
	// Use the newest complete frame when immediate presentation was requested.
	if (present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR && !present_modes.has(present_mode) &&
			present_modes.has(VK_PRESENT_MODE_MAILBOX_KHR) && OS::get_singleton()->get_model_name() == "PKK110") {
		present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
		surface->vsync_mode = DisplayServerEnums::VSYNC_MAILBOX;
	}
#endif
	bool present_mode_available = present_modes.has(present_mode);
	if (!present_mode_available) {
		// Present mode is not available, fall back to FIFO which is guaranteed to be supported.
		WARN_PRINT(vformat("The requested V-Sync mode %s is not available. Falling back to V-Sync mode Enabled.", present_mode_name));
		surface->vsync_mode = DisplayServerEnums::VSYNC_ENABLED;
		present_mode = VkPresentModeKHR::VK_PRESENT_MODE_FIFO_KHR;
	}

	// Clamp the desired image count to the surface's capabilities.
	uint32_t desired_swapchain_images = MAX(p_desired_framebuffer_count, surface_capabilities.minImageCount);
	if (surface_capabilities.maxImageCount > 0) {
		// Only clamp to the max image count if it's defined. A max image count of 0 means there's no upper limit to the amount of images.
		desired_swapchain_images = MIN(desired_swapchain_images, surface_capabilities.maxImageCount);
	}

	// Refer to the comment in command_queue_present() for more details.
	VkSurfaceTransformFlagBitsKHR surface_transform_bits = surface_capabilities.currentTransform;

	VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if (OS::get_singleton()->is_layered_allowed() || !(surface_capabilities.supportedCompositeAlpha & composite_alpha)) {
		// Find a supported composite alpha mode - one of these is guaranteed to be set.
		VkCompositeAlphaFlagBitsKHR composite_alpha_flags[4] = {
			VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
			VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
			VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
			VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
		};

		for (uint32_t i = 0; i < ARRAY_SIZE(composite_alpha_flags); i++) {
			if (surface_capabilities.supportedCompositeAlpha & composite_alpha_flags[i]) {
				composite_alpha = composite_alpha_flags[i];
				break;
			}
		}
		has_comp_alpha[(uint64_t)p_cmd_queue.id] = (composite_alpha != VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
	}

	// Determine the format and color space for the swap chain.
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	RDD::ColorSpace rdd_color_space = COLOR_SPACE_REC709_NONLINEAR_SRGB;
	if (!_determine_swap_chain_format(swap_chain->surface, format, color_space, rdd_color_space)) {
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Vulkan surface did not return any valid formats.");
	}

	VkSwapchainCreateInfoKHR swap_create_info = {};
	swap_create_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swap_create_info.surface = surface->vk_surface;
	swap_create_info.minImageCount = desired_swapchain_images;
	swap_create_info.imageFormat = format;
	swap_create_info.imageColorSpace = color_space;
	swap_create_info.imageExtent = extent;
	swap_create_info.imageArrayLayers = 1;
	swap_create_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	swap_create_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swap_create_info.preTransform = surface_transform_bits;
	switch (swap_create_info.preTransform) {
		case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR:
			swap_chain->pre_transform_rotation_degrees = 0;
			break;
		case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
			swap_chain->pre_transform_rotation_degrees = 90;
			break;
		case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
			swap_chain->pre_transform_rotation_degrees = 180;
			break;
		case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
			swap_chain->pre_transform_rotation_degrees = 270;
			break;
		default:
			WARN_PRINT("Unexpected swap_create_info.preTransform = " + itos(swap_create_info.preTransform) + ".");
			swap_chain->pre_transform_rotation_degrees = 0;
			break;
	}
	swap_create_info.compositeAlpha = composite_alpha;
	swap_create_info.presentMode = present_mode;
	swap_create_info.clipped = true;
	swap_create_info.oldSwapchain = old_vk_swapchain;
	err = device_functions.CreateSwapchainKHR(vk_device, &swap_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SWAPCHAIN_KHR), &swap_chain->vk_swapchain);
	if (err == VK_ERROR_FORMAT_NOT_SUPPORTED && rdd_color_space != COLOR_SPACE_REC709_NONLINEAR_SRGB &&
			_determine_swap_chain_format(swap_chain->surface, format, color_space, rdd_color_space, true)) {
		swap_create_info.imageFormat = format;
		swap_create_info.imageColorSpace = color_space;
		err = device_functions.CreateSwapchainKHR(vk_device, &swap_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SWAPCHAIN_KHR), &swap_chain->vk_swapchain);
	}
	if (old_vk_swapchain != VK_NULL_HANDLE) {
		device_functions.DestroySwapchainKHR(vk_device, old_vk_swapchain, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SWAPCHAIN_KHR));
		old_vk_swapchain = VK_NULL_HANDLE;
	}
	if (err == VK_ERROR_SURFACE_LOST_KHR) {
		return ERR_SKIP;
	}
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't create Vulkan swapchain (VkResult error %d).", err));
	swap_chain->rdd_color_space = rdd_color_space;
	// Metadata belongs to the new VkSwapchainKHR even if luminance is unchanged.
	swap_chain->hdr_meta_peak_nits = 0.0f;
	swap_chain->hdr_meta_paper_white_nits = 0.0f;
	_apply_swap_chain_hdr_metadata(swap_chain);

#if defined(SWAPPY_FRAME_PACING_ENABLED)
	if (swappy_frame_pacer_enable) {
		SwappyVk_initAndGetRefreshCycleDuration(get_jni_env(), static_cast<OS_Android *>(OS::get_singleton())->get_godot_java()->get_activity(), physical_device,
				vk_device, swap_chain->vk_swapchain, &swap_chain->refresh_duration);
		// When recreating the swapchain after returning from an external Activity (e.g. Android SAF
		// file picker), the display may still be transitioning back from 60 Hz. Prefer the shortest
		// supported refresh period so Swappy does not lock a high-refresh panel down to 60 Hz.
		int supported_count = SwappyVk_getSupportedRefreshPeriodsNS(nullptr, 0, swap_chain->vk_swapchain);
		if (supported_count > 0) {
			TightLocalVector<uint64_t> supported_periods;
			supported_periods.resize(supported_count);
			int fetched = MIN(SwappyVk_getSupportedRefreshPeriodsNS(supported_periods.ptr(), supported_count, swap_chain->vk_swapchain), supported_count);
			uint64_t best_period = swap_chain->refresh_duration;
			for (int i = 0; i < fetched; i++) {
				if (supported_periods[i] > 0 && (best_period == 0 || supported_periods[i] < best_period)) {
					best_period = supported_periods[i];
				}
			}
			if (best_period > 0 && (swap_chain->refresh_duration == 0 || best_period < swap_chain->refresh_duration)) {
				swap_chain->refresh_duration = best_period;
			}
		}
		SwappyVk_setWindow(vk_device, swap_chain->vk_swapchain, static_cast<OS_Android *>(OS::get_singleton())->get_native_window());
		const int max_fps = Engine::get_singleton() ? Engine::get_singleton()->get_max_fps() : 0;
		const uint64_t max_time = max_fps > 0 ? uint64_t((1000.0 * 1000.0 * 1000.0) / max_fps) : 0;
		SwappyVk_setSwapIntervalNS(vk_device, swap_chain->vk_swapchain, MAX(swap_chain->refresh_duration, max_time));

		enum SwappyModes {
			PIPELINE_FORCED_ON,
			AUTO_FPS_PIPELINE_FORCED_ON,
			AUTO_FPS_AUTO_PIPELINE,
		};

		switch (swappy_mode) {
			case PIPELINE_FORCED_ON:
				SwappyVk_setAutoSwapInterval(false);
				SwappyVk_setAutoPipelineMode(false);
				break;
			case AUTO_FPS_PIPELINE_FORCED_ON:
				SwappyVk_setAutoSwapInterval(true);
				SwappyVk_setAutoPipelineMode(false);
				break;
			case AUTO_FPS_AUTO_PIPELINE:
				SwappyVk_setAutoSwapInterval(true);
				SwappyVk_setAutoPipelineMode(true);
				break;
		}
	}
#endif

	uint32_t image_count = 0;
	err = device_functions.GetSwapchainImagesKHR(vk_device, swap_chain->vk_swapchain, &image_count, nullptr);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan swapchain images (VkResult error %d).", err));

	swap_chain->images.resize(image_count);
	err = device_functions.GetSwapchainImagesKHR(vk_device, swap_chain->vk_swapchain, &image_count, swap_chain->images.ptr());
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't get Vulkan swapchain images (VkResult error %d).", err));

	VkImageViewCreateInfo view_create_info = {};
	view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view_create_info.format = format;
	view_create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	view_create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	view_create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	view_create_info.components.a = VK_COMPONENT_SWIZZLE_A;
	view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	view_create_info.subresourceRange.levelCount = 1;
	view_create_info.subresourceRange.layerCount = 1;

	swap_chain->image_views.reserve(image_count);

	VkImageView image_view;
	for (uint32_t i = 0; i < image_count; i++) {
		view_create_info.image = swap_chain->images[i];
		err = vkCreateImageView(vk_device, &view_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_IMAGE_VIEW), &image_view);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't create Vulkan image view for swapchain image (VkResult error %d).", err));

		swap_chain->image_views.push_back(image_view);
	}

	swap_chain->framebuffers.reserve(image_count);

	// Create the render pass for the chosen format.
	VkAttachmentDescription2KHR attachment = {};
	attachment.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2_KHR;
	attachment.format = format;
	attachment.samples = VK_SAMPLE_COUNT_1_BIT;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

	VkAttachmentReference2KHR color_reference = {};
	color_reference.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2_KHR;
	color_reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	VkSubpassDescription2KHR subpass = {};
	subpass.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2_KHR;
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &color_reference;

	VkRenderPassCreateInfo2KHR pass_info = {};
	pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2_KHR;
	pass_info.attachmentCount = 1;
	pass_info.pAttachments = &attachment;
	pass_info.subpassCount = 1;
	pass_info.pSubpasses = &subpass;

	VkRenderPass vk_render_pass = VK_NULL_HANDLE;
	err = _create_render_pass(vk_device, &pass_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_RENDER_PASS), &vk_render_pass);
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't create Vulkan render pass for swapchain (VkResult error %d).", err));

	RenderPassInfo *render_pass_info = VersatileResource::allocate<RenderPassInfo>(resources_allocator);
	render_pass_info->vk_render_pass = vk_render_pass;

	DEV_ASSERT(swap_chain->render_pass.id == 0);
	swap_chain->render_pass = RenderPassID(render_pass_info);

	// Create a compatible DONT_CARE render pass for full-screen swapchain blits (avoids TBDR GMEM clear).
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	VkRenderPass vk_render_pass_dont_care = VK_NULL_HANDLE;
	err = _create_render_pass(vk_device, &pass_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_RENDER_PASS), &vk_render_pass_dont_care);
	if (err == VK_SUCCESS) {
		RenderPassInfo *dont_care_info = VersatileResource::allocate<RenderPassInfo>(resources_allocator);
		dont_care_info->vk_render_pass = vk_render_pass_dont_care;
		DEV_ASSERT(swap_chain->render_pass_dont_care.id == 0);
		swap_chain->render_pass_dont_care = RenderPassID(dont_care_info);
	}

	VkFramebufferCreateInfo fb_create_info = {};
	fb_create_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	fb_create_info.renderPass = vk_render_pass;
	fb_create_info.attachmentCount = 1;
	fb_create_info.width = surface->width;
	fb_create_info.height = surface->height;
	fb_create_info.layers = 1;

	VkFramebuffer vk_framebuffer;
	for (uint32_t i = 0; i < image_count; i++) {
		fb_create_info.pAttachments = &swap_chain->image_views[i];
		err = vkCreateFramebuffer(vk_device, &fb_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FRAMEBUFFER), &vk_framebuffer);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, ERR_CANT_CREATE, vformat("Couldn't create Vulkan framebuffer for swapchain image (VkResult error %d).", err));

		Framebuffer *framebuffer = memnew(Framebuffer);
		framebuffer->vk_framebuffer = vk_framebuffer;
		framebuffer->swap_chain_image = swap_chain->images[i];
		framebuffer->swap_chain_image_subresource_range = view_create_info.subresourceRange;
		swap_chain->framebuffers.push_back(RDD::FramebufferID(framebuffer));
	}

	VkSemaphore vk_semaphore = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < image_count; i++) {
		VkSemaphoreCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

		err = vkCreateSemaphore(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE), &vk_semaphore);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, FAILED, vformat("Couldn't create Vulkan semaphore for swapchain image (VkResult error %d).", err));

		swap_chain->present_semaphores.push_back(vk_semaphore);
	}

	swap_chain->format = format;
	swap_chain->color_space = color_space;

	// Once everything's been created correctly, indicate the surface no longer needs to be resized.
	context_driver->surface_set_needs_resize(swap_chain->surface, false);

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverVulkan::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	DEV_ASSERT(p_cmd_queue);
	DEV_ASSERT(p_swap_chain);

	CommandQueue *command_queue = (CommandQueue *)(p_cmd_queue.id);
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	if ((swap_chain->vk_swapchain == VK_NULL_HANDLE) || context_driver->surface_get_needs_resize(swap_chain->surface)) {
		// The surface does not have a valid swap chain or it indicates it requires a resize.
		r_resize_required = true;
		return FramebufferID();
	}

	_apply_swap_chain_hdr_metadata(swap_chain);

	VkResult err;
	VkSemaphore semaphore = VK_NULL_HANDLE;
	uint32_t semaphore_index = 0;
	if (command_queue->free_image_semaphores.is_empty()) {
		// Add a new semaphore if none are free.
		VkSemaphoreCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		err = vkCreateSemaphore(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SEMAPHORE), &semaphore);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, FramebufferID(), vformat("Couldn't create Vulkan semaphore for acquiring swapchain image (VkResult error %d).", err));

		semaphore_index = command_queue->image_semaphores.size();
		command_queue->image_semaphores.push_back(semaphore);
		command_queue->image_semaphores_swap_chains.push_back(swap_chain);
	} else {
		// Pick a free semaphore.
		uint32_t free_index = command_queue->free_image_semaphores.size() - 1;
		semaphore_index = command_queue->free_image_semaphores[free_index];
		command_queue->image_semaphores_swap_chains[semaphore_index] = swap_chain;
		command_queue->free_image_semaphores.remove_at(free_index);
		semaphore = command_queue->image_semaphores[semaphore_index];
	}

	// Store in the swap chain the acquired semaphore.
	swap_chain->command_queues_acquired.push_back(command_queue);
	swap_chain->command_queues_acquired_semaphores.push_back(semaphore_index);

#ifdef ANDROID_ENABLED
	constexpr uint64_t kAcquireTimeoutNs = 100000000ULL; // 100ms guard against Android background/lock ANR.
	const int64_t acquire_wait_t0 = _android_monotonic_time_ns();
#else
	constexpr uint64_t kAcquireTimeoutNs = UINT64_MAX;
#endif
	err = device_functions.AcquireNextImageKHR(vk_device, swap_chain->vk_swapchain, kAcquireTimeoutNs, semaphore, VK_NULL_HANDLE, &swap_chain->image_index);
#ifdef ANDROID_ENABLED
	if (acquire_wait_t0 > 0) {
		const int64_t acquire_wait_t1 = _android_monotonic_time_ns();
		if (acquire_wait_t1 > acquire_wait_t0) {
			android_frame_vsync_wait_ns.fetch_add(static_cast<uint64_t>(acquire_wait_t1 - acquire_wait_t0), std::memory_order_relaxed);
		}
	}
#endif
	if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_ERROR_SURFACE_LOST_KHR) {
		// Out of date / surface lost may leave the semaphore unusable; _recreate_image_semaphore
		// releases it from swap_chain->command_queues_acquired and returns it to free_image_semaphores.
		bool semaphore_recreated = _recreate_image_semaphore(command_queue, semaphore_index, true);
		ERR_FAIL_COND_V_MSG(!semaphore_recreated, FramebufferID(), "Couldn't recreate Vulkan semaphore after swapchain becoming out of date or lost.");

		// Swap chain is out of date / lost and must be recreated.
		r_resize_required = true;
		return FramebufferID();
	} else if (err != VK_SUCCESS && err != VK_SUBOPTIMAL_KHR) {
		// Release the unused semaphore so repeated timeouts/errors do not leak semaphores.
		if (err == VK_TIMEOUT || err == VK_NOT_READY) {
			_release_image_semaphore(command_queue, semaphore_index, true);
			command_queue->free_image_semaphores.push_back(semaphore_index);
		} else {
			_recreate_image_semaphore(command_queue, semaphore_index, true);
		}
		return FramebufferID();
	}

	// Indicate the command queue should wait on these semaphores on the next submission and that it should
	// indicate they're free again on the next fence.
	command_queue->pending_semaphores_for_execute.push_back(semaphore_index);
	command_queue->pending_semaphores_for_fence.push_back(semaphore_index);

	// Return the corresponding framebuffer to the new current image.
	FramebufferID framebuffer_id = swap_chain->framebuffers[swap_chain->image_index];
	Framebuffer *framebuffer = (Framebuffer *)(framebuffer_id.id);
	framebuffer->swap_chain_acquired = true;
	return framebuffer_id;
}

RDD::RenderPassID RenderingDeviceDriverVulkan::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	return swap_chain->render_pass;
}

RDD::RenderPassID RenderingDeviceDriverVulkan::swap_chain_get_render_pass_dont_care(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	return swap_chain->render_pass_dont_care.id != 0 ? swap_chain->render_pass_dont_care : swap_chain->render_pass;
}

int RenderingDeviceDriverVulkan::swap_chain_get_pre_rotation_degrees(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	return swap_chain->pre_transform_rotation_degrees;
}

RDD::DataFormat RenderingDeviceDriverVulkan::swap_chain_get_format(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	switch (swap_chain->format) {
		case VK_FORMAT_UNDEFINED:
			return DATA_FORMAT_MAX;
		case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
			return DATA_FORMAT_A2B10G10R10_UNORM_PACK32;
		case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
			return DATA_FORMAT_A2R10G10B10_UNORM_PACK32;
		case VK_FORMAT_B8G8R8A8_UNORM:
			return DATA_FORMAT_B8G8R8A8_UNORM;
		case VK_FORMAT_R8G8B8A8_UNORM:
			return DATA_FORMAT_R8G8B8A8_UNORM;
		case VK_FORMAT_R16G16B16A16_SFLOAT:
			return DATA_FORMAT_R16G16B16A16_SFLOAT;
		default:
			DEV_ASSERT(false && "Unknown swap chain format.");
			return DATA_FORMAT_MAX;
	}
}

RDD::ColorSpace RenderingDeviceDriverVulkan::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	return swap_chain->rdd_color_space;
}

bool RenderingDeviceDriverVulkan::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	RenderingContextDriverVulkan::Surface *surface = (RenderingContextDriverVulkan::Surface *)(swap_chain->surface);
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();

	TightLocalVector<VkSurfaceFormatKHR> formats;
	if (!_query_vulkan_surface_formats(functions, physical_device, surface->vk_surface, formats)) {
		return false;
	}
	const uint32_t format_count = formats.size();

	// If the format list includes just one entry of VK_FORMAT_UNDEFINED, the surface has no preferred format.
	// Just to be safe, we assume this means HDR will not be supported.
	if (format_count == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
		return false;
	}

	bool colorspace_supported = context_driver->is_colorspace_supported();

	// Determine which formats to prefer based on the requested capabilities.
	// Our preferred HDR format is 16-bit float + extended linear.
	FixedVector<FormatCandidate, 4> hdr_formats;
	if (context_driver->is_colorspace_externally_managed()) {
		// When the colorspace is managed externally to the driver we need to disable its color management.
		// The colorspace which disables color management is VK_COLOR_SPACE_PASS_THROUGH_EXT.
		hdr_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_PASS_THROUGH_EXT, COLOR_SPACE_REC709_LINEAR });

		// SRGB_NONLINEAR_KHR is required for some NVIDIA drivers that support HDR output but do not support PASS_THROUGH_EXT.
		hdr_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, COLOR_SPACE_REC709_LINEAR });
	} else if (colorspace_supported) {
#ifndef ANDROID_ENABLED
		hdr_formats.push_back({ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT, COLOR_SPACE_REC709_LINEAR });
#endif
		hdr_formats.push_back({ VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, COLOR_SPACE_REC2020_PQ });
		hdr_formats.push_back({ VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, COLOR_SPACE_REC2020_PQ });
	} else {
		return false;
	}

	for (const FormatCandidate &candidate : hdr_formats) {
		for (uint32_t i = 0; i < format_count; i++) {
			if (formats[i].format == candidate.format && formats[i].colorSpace == candidate.colorspace) {
				return true;
			}
		}
	}

	return false;
}

void RenderingDeviceDriverVulkan::swap_chain_set_max_fps(SwapChainID p_swap_chain, int p_max_fps) {
	DEV_ASSERT(p_swap_chain.id != 0);

#ifdef SWAPPY_FRAME_PACING_ENABLED
	if (!swappy_frame_pacer_enable) {
		return;
	}

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	if (swap_chain->vk_swapchain != VK_NULL_HANDLE) {
		const uint64_t max_time = p_max_fps > 0 ? uint64_t((1000.0 * 1000.0 * 1000.0) / p_max_fps) : 0;
		SwappyVk_setSwapIntervalNS(vk_device, swap_chain->vk_swapchain, MAX(swap_chain->refresh_duration, max_time));
	}
#endif
}

void RenderingDeviceDriverVulkan::swap_chain_free(SwapChainID p_swap_chain) {
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	_swap_chain_release(swap_chain);

	memdelete(swap_chain);
}

/*********************/
/**** FRAMEBUFFER ****/
/*********************/

RDD::FramebufferID RenderingDeviceDriverVulkan::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	ERR_FAIL_COND_V(p_attachments.size() > 0 && !p_attachments.ptr(), FramebufferID());
	RenderPassInfo *render_pass = (RenderPassInfo *)(p_render_pass.id);

	uint32_t fragment_density_map_offsets_layers = 0;
	VkImageView *vk_img_views = ALLOCA_ARRAY(VkImageView, p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *texture = (const TextureInfo *)p_attachments[i].id;
		vk_img_views[i] = texture->vk_view;
	}

	VkFramebufferCreateInfo framebuffer_create_info = {};
	framebuffer_create_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	framebuffer_create_info.renderPass = render_pass->vk_render_pass;
	framebuffer_create_info.attachmentCount = p_attachments.size();
	framebuffer_create_info.pAttachments = vk_img_views;
	framebuffer_create_info.width = p_width;
	framebuffer_create_info.height = p_height;
	framebuffer_create_info.layers = 1;

	VkFramebuffer vk_framebuffer = VK_NULL_HANDLE;
	VkResult err = vkCreateFramebuffer(vk_device, &framebuffer_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FRAMEBUFFER), &vk_framebuffer);
	ERR_FAIL_COND_V_MSG(err, FramebufferID(), vformat("Couldn't create Vulkan framebuffer (VkResult error %d).", err));

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCreateFramebuffer 0x%uX with %d attachments", uint64_t(vk_framebuffer), p_attachments.size()));
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *attachment_info = (const TextureInfo *)p_attachments[i].id;
		print_line(vformat("  Attachment #%d: IMAGE 0x%uX VIEW 0x%uX", i, uint64_t(attachment_info->vk_view_create_info.image), uint64_t(attachment_info->vk_view)));
	}
#endif

	Framebuffer *framebuffer = memnew(Framebuffer);
	framebuffer->vk_framebuffer = vk_framebuffer;
	framebuffer->fragment_density_map_offsets_layers = fragment_density_map_offsets_layers;
	return FramebufferID(framebuffer);
}

void RenderingDeviceDriverVulkan::framebuffer_free(FramebufferID p_framebuffer) {
	Framebuffer *framebuffer = (Framebuffer *)(p_framebuffer.id);
	vkDestroyFramebuffer(vk_device, framebuffer->vk_framebuffer, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FRAMEBUFFER));
	memdelete(framebuffer);
}

/****************/
/**** SHADER ****/
/****************/

static VkShaderStageFlagBits RD_STAGE_TO_VK_SHADER_STAGE_BITS[RDD::SHADER_STAGE_MAX] = {
	VK_SHADER_STAGE_VERTEX_BIT,
	VK_SHADER_STAGE_FRAGMENT_BIT,
	VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
	VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
	VK_SHADER_STAGE_COMPUTE_BIT,
	VK_SHADER_STAGE_RAYGEN_BIT_KHR,
	VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
	VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
	VK_SHADER_STAGE_MISS_BIT_KHR,
	VK_SHADER_STAGE_INTERSECTION_BIT_KHR,
};

VkResult RenderingDeviceDriverVulkan::_acquire_descriptor_set_layout(const VkDescriptorSetLayoutCreateInfo &p_create_info, VkDescriptorSetLayout &r_layout) {
	LocalVector<VkDescriptorSetLayoutBinding> sorted_bindings;
	if (p_create_info.bindingCount > 0 && p_create_info.pBindings != nullptr) {
		sorted_bindings.resize(p_create_info.bindingCount);
		for (uint32_t i = 0; i < p_create_info.bindingCount; ++i) {
			sorted_bindings[i] = p_create_info.pBindings[i];
		}
		// Canonical ascending sort by binding index (insertion sort: O(N) when already sorted).
		for (uint32_t i = 1; i < sorted_bindings.size(); ++i) {
			VkDescriptorSetLayoutBinding key_b = sorted_bindings[i];
			uint32_t j = i;
			while (j > 0 && sorted_bindings[j - 1].binding > key_b.binding) {
				sorted_bindings[j] = sorted_bindings[j - 1];
				--j;
			}
			sorted_bindings[j] = key_b;
		}
	}

	DescriptorSetLayoutKey key;
	key.bindings.resize(sorted_bindings.size());
	DescriptorSetLayoutBindingKey *key_bindings_w = key.bindings.ptrw();
	for (uint32_t i = 0; i < sorted_bindings.size(); ++i) {
		const VkDescriptorSetLayoutBinding &b = sorted_bindings[i];
		DescriptorSetLayoutBindingKey &bk = key_bindings_w[i];
		bk.binding = b.binding;
		bk.descriptor_type = b.descriptorType;
		bk.descriptor_count = b.descriptorCount;
		bk.stage_flags = b.stageFlags;
		if (b.pImmutableSamplers != nullptr && b.descriptorCount > 0) {
			bk.immutable_samplers.resize(b.descriptorCount);
			uint64_t *imm_w = bk.immutable_samplers.ptrw();
			for (uint32_t s = 0; s < b.descriptorCount; ++s) {
				imm_w[s] = (uint64_t)b.pImmutableSamplers[s];
			}
		}
	}

	MutexLock lock(layout_cache_mutex);
	if (const VkDescriptorSetLayout *cached = descriptor_set_layout_cache.getptr(key)) {
		r_layout = *cached;
		return VK_SUCCESS;
	}

	VkDescriptorSetLayoutCreateInfo canonical_ci = p_create_info;
	canonical_ci.bindingCount = sorted_bindings.size();
	canonical_ci.pBindings = sorted_bindings.is_empty() ? nullptr : sorted_bindings.ptr();

	VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	VkResult res = vkCreateDescriptorSetLayout(vk_device, &canonical_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT), &layout);
	if (res == VK_SUCCESS) {
		descriptor_set_layout_cache.insert(key, layout);
		r_layout = layout;
	}
	return res;
}

VkResult RenderingDeviceDriverVulkan::_acquire_pipeline_layout(const VkDescriptorSetLayout *p_set_layouts, uint32_t p_set_layout_count, VkShaderStageFlags p_push_constant_stages, uint32_t p_push_constant_size, VkPipelineLayout &r_layout) {
	PipelineLayoutKey key;
	key.set_layouts.resize(p_set_layout_count);
	uint64_t *set_layouts_w = key.set_layouts.ptrw();
	for (uint32_t i = 0; i < p_set_layout_count; ++i) {
		set_layouts_w[i] = (uint64_t)p_set_layouts[i];
	}
	key.push_constant_size = p_push_constant_size;
	key.push_constant_stages = (p_push_constant_size > 0) ? p_push_constant_stages : 0;

	MutexLock lock(layout_cache_mutex);
	if (const VkPipelineLayout *cached = pipeline_layout_cache.getptr(key)) {
		r_layout = *cached;
		return VK_SUCCESS;
	}

	VkPipelineLayoutCreateInfo pipeline_layout_create_info = {};
	pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipeline_layout_create_info.setLayoutCount = p_set_layout_count;
	pipeline_layout_create_info.pSetLayouts = p_set_layout_count > 0 ? p_set_layouts : nullptr;

	VkPushConstantRange push_constant_range = {};
	if (p_push_constant_size > 0) {
		push_constant_range.stageFlags = p_push_constant_stages;
		push_constant_range.offset = 0;
		push_constant_range.size = p_push_constant_size;
		pipeline_layout_create_info.pushConstantRangeCount = 1;
		pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
	}

	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkResult res = vkCreatePipelineLayout(vk_device, &pipeline_layout_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_LAYOUT), &layout);
	if (res == VK_SUCCESS) {
		pipeline_layout_cache.insert(key, layout);
		r_layout = layout;
	}
	return res;
}

void RenderingDeviceDriverVulkan::_scan_compute_spirv_subgroup_metadata(const uint8_t *p_bytes, uint32_t p_size, uint32_t r_local_size[3], bool &r_uses_subgroup_ops) {
	r_local_size[0] = 0;
	r_local_size[1] = 0;
	r_local_size[2] = 0;
	r_uses_subgroup_ops = false;

	if (p_bytes == nullptr || p_size < 20u || (p_size & 3u) != 0u) {
		return;
	}

	auto read_u32 = [p_bytes](uint32_t p_word_idx) -> uint32_t {
		uint32_t v = 0;
		memcpy(&v, p_bytes + size_t(p_word_idx) * 4u, sizeof(uint32_t));
		return v;
	};

	if (read_u32(0) != 0x07230203u) {
		return;
	}

	const uint32_t total_words = p_size / 4u;
	bool has_dynamic_local_size = false;
	uint32_t idx = 5u;
	while (idx < total_words) {
		const uint32_t inst = read_u32(idx);
		const uint32_t word_count = inst >> 16;
		const uint32_t opcode = inst & 0xFFFFu;
		if (word_count == 0u || idx + word_count > total_words) {
			break;
		}
		if (opcode == 54u) { // OpFunction: all capabilities, execution modes, and annotations precede functions.
			break;
		}
		if (opcode == 17u && word_count >= 2u) { // OpCapability
			const uint32_t cap = read_u32(idx + 1u);
			if (cap >= 61u && cap <= 69u) { // GroupNonUniform*
				r_uses_subgroup_ops = true;
			}
		} else if (opcode == 16u && word_count >= 6u) { // OpExecutionMode
			if (read_u32(idx + 2u) == 17u) { // LocalSize
				r_local_size[0] = read_u32(idx + 3u);
				r_local_size[1] = read_u32(idx + 4u);
				r_local_size[2] = read_u32(idx + 5u);
			}
		} else if (opcode == 331u && word_count >= 3u) { // OpExecutionModeId
			if (read_u32(idx + 2u) == 38u) { // LocalSizeId
				has_dynamic_local_size = true;
			}
		} else if (opcode == 71u && word_count >= 4u) { // OpDecorate
			if (read_u32(idx + 2u) == 11u && read_u32(idx + 3u) == 25u) { // BuiltIn WorkgroupSize
				has_dynamic_local_size = true;
			}
		}
		idx += word_count;
	}

	if (has_dynamic_local_size) {
		r_local_size[0] = 0;
		r_local_size[1] = 0;
		r_local_size[2] = 0;
	}
}

void RenderingDeviceDriverVulkan::_apply_compute_subgroup_size_control(const uint32_t p_local_size[3], bool p_uses_subgroup_ops, VkPipelineShaderStageCreateInfo &r_stage, VkPipelineShaderStageRequiredSubgroupSizeCreateInfo &r_req_info) const {
	if (!subgroup_capabilities.size_control_is_supported || !subgroup_capabilities.required_size_compute_supported) {
		return;
	}
	const uint64_t total_invocations = uint64_t(p_local_size[0]) * uint64_t(p_local_size[1]) * uint64_t(p_local_size[2]);
	if (total_invocations == 0u) {
		return;
	}
	const uint32_t vendor_id = physical_device_properties.vendorID;
	if (!p_uses_subgroup_ops && qualcomm_vk11_barrier_errata) {
		return;
	}
	if (!p_uses_subgroup_ops && !(vendor_id == 0x5143u && total_invocations >= 64u)) {
		return;
	}

	uint32_t req_sg = 0u;
	if (vendor_id == 0x13B5u) { // ARM Mali
		req_sg = 16u;
	} else if (vendor_id == 0x5143u) { // Qualcomm Adreno
		req_sg = CLAMP(64u, subgroup_capabilities.min_size, subgroup_capabilities.max_size);
	} else {
		return;
	}

	// Strict VUID-02754 / 02755 / 02756 / 02760 / 02761 / 02762 compliance.
	const bool is_pow2 = (req_sg != 0u) && ((req_sg & (req_sg - 1u)) == 0u);
	if (!is_pow2 ||
			req_sg < subgroup_capabilities.min_size ||
			req_sg > subgroup_capabilities.max_size ||
			subgroup_capabilities.max_compute_workgroup_subgroups == 0u ||
			total_invocations > uint64_t(req_sg) * uint64_t(subgroup_capabilities.max_compute_workgroup_subgroups)) {
		return;
	}

	r_req_info = {};
	r_req_info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
	r_req_info.pNext = r_stage.pNext;
	r_req_info.requiredSubgroupSize = req_sg;
	r_stage.pNext = &r_req_info;

	// VUID-02784 / 02785: require full subgroups only when supported and local_size_x is a multiple of req_sg.
	if (subgroup_capabilities.compute_full_subgroups_is_supported && (p_local_size[0] % req_sg) == 0u) {
		r_stage.flags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
	}
}

RDD::ShaderID RenderingDeviceDriverVulkan::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	ERR_FAIL_COND_V_MSG(
			shader_refl.uniform_sets.size() > physical_device_properties.limits.maxBoundDescriptorSets,
			ShaderID(),
			vformat("Shader '%s' requires %d descriptor sets, exceeding Vulkan device maxBoundDescriptorSets (%d).",
					String(p_shader_container->shader_name.get_data()),
					int64_t(shader_refl.uniform_sets.size()),
					int64_t(physical_device_properties.limits.maxBoundDescriptorSets)));
	ERR_FAIL_COND_V_MSG(
			shader_refl.push_constant_size > physical_device_properties.limits.maxPushConstantsSize,
			ShaderID(),
			vformat("Shader '%s' push constants (%d bytes) exceed Vulkan device maxPushConstantsSize (%d bytes).",
					String(p_shader_container->shader_name.get_data()),
					int64_t(shader_refl.push_constant_size),
					int64_t(physical_device_properties.limits.maxPushConstantsSize)));
	ShaderInfo shader_info;
	shader_info.name = p_shader_container->shader_name.get_data();
	shader_info.push_constant_size = shader_refl.push_constant_size;

	for (uint32_t i = 0; i < SHADER_STAGE_MAX; i++) {
		if (shader_refl.push_constant_stages.has_flag((ShaderStage)(1 << i))) {
			shader_info.vk_push_constant_stages |= RD_STAGE_TO_VK_SHADER_STAGE_BITS[i];
		}
	}

	// Set bindings.
	Vector<Vector<VkDescriptorSetLayoutBinding>> vk_set_bindings;
	vk_set_bindings.resize(shader_refl.uniform_sets.size());
	for (uint32_t i = 0; i < shader_refl.uniform_sets.size(); i++) {
		for (uint32_t j = 0; j < shader_refl.uniform_sets[i].size(); j++) {
			const ShaderUniform &uniform = shader_refl.uniform_sets[i][j];
			VkDescriptorSetLayoutBinding layout_binding = {};
			layout_binding.binding = uniform.binding;
			layout_binding.descriptorCount = 1;
			for (uint32_t k = 0; k < SHADER_STAGE_MAX; k++) {
				if ((uniform.stages.has_flag(ShaderStage(1U << k)))) {
					layout_binding.stageFlags |= RD_STAGE_TO_VK_SHADER_STAGE_BITS[k];
				}
			}

			switch (uniform.type) {
				case UNIFORM_TYPE_SAMPLER: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
					layout_binding.descriptorCount = uniform.length;
					// Immutable samplers: here they get set in the layoutbinding, given that they will not be changed later.
					int immutable_bind_index = -1;
					if (immutable_samplers_enabled && p_immutable_samplers.size() > 0) {
						for (int k = 0; k < p_immutable_samplers.size(); k++) {
							if (p_immutable_samplers[k].binding == layout_binding.binding) {
								immutable_bind_index = k;
								break;
							}
						}
						if (immutable_bind_index >= 0) {
							layout_binding.pImmutableSamplers = (VkSampler *)&p_immutable_samplers[immutable_bind_index].ids[0].id;
						}
					}
				} break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					layout_binding.descriptorCount = uniform.length;
				} break;
				case UNIFORM_TYPE_TEXTURE: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
					layout_binding.descriptorCount = uniform.length;
				} break;
				case UNIFORM_TYPE_IMAGE: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
					layout_binding.descriptorCount = uniform.length;
				} break;
				case UNIFORM_TYPE_TEXTURE_BUFFER: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
					layout_binding.descriptorCount = uniform.length;
				} break;
				case UNIFORM_TYPE_IMAGE_BUFFER: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
				} break;
				case UNIFORM_TYPE_UNIFORM_BUFFER: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
				} break;
				case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				} break;
				case UNIFORM_TYPE_STORAGE_BUFFER: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				} break;
				case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
				} break;
				case UNIFORM_TYPE_INPUT_ATTACHMENT: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
				} break;
				case UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
					layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
				} break;
				default: {
					DEV_ASSERT(false);
				}
			}

			vk_set_bindings.write[i].push_back(layout_binding);
		}
	}

	// Modules.
	VkResult res;
	String error_text;
	Vector<uint8_t> decompressed_code;
	VkShaderModule vk_module;
	PackedByteArray decoded_spirv;
	const bool use_respv = (RESPV_ENABLED == 1) && !adreno_8xx_disable_respv_workaround && !shader_container_format.get_debug_info_enabled();
	const bool store_respv = use_respv && !shader_refl.specialization_constants.is_empty();
	const int64_t stage_count = shader_refl.stages_vector.size();
	shader_info.vk_stages_create_info.reserve(stage_count);
	shader_info.original_stage_size.reserve(stage_count);

#if RECORD_PIPELINE_STATISTICS
	shader_info.spirv_stage_bytes.reserve(stage_count);
#endif

	if (store_respv) {
		shader_info.respv_stage_shaders.reserve(stage_count);
	}

	for (int i = 0; i < stage_count; i++) {
		const RenderingShaderContainer::Shader &shader = p_shader_container->shaders[i];
		bool requires_decompression = (shader.code_decompressed_size > 0);
		if (requires_decompression) {
			decompressed_code.resize(shader.code_decompressed_size);
			bool decompressed = p_shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size());
			if (!decompressed) {
				error_text = vformat("Failed to decompress code on shader stage %s.", String(SHADER_STAGE_NAMES[shader_refl.stages_vector[i]]));
				break;
			}
		}

		const uint8_t *smolv_input = requires_decompression ? decompressed_code.ptr() : shader.code_compressed_bytes.ptr();
		uint32_t smolv_input_size = requires_decompression ? decompressed_code.size() : shader.code_compressed_bytes.size();
		if (shader.code_compression_flags & RenderingShaderContainerVulkan::COMPRESSION_FLAG_SMOLV) {
			decoded_spirv.resize(smolv::GetDecodedBufferSize(smolv_input, smolv_input_size));
			if (decoded_spirv.is_empty()) {
				error_text = vformat("Malformed smolv input on shader stage %s.", String(SHADER_STAGE_NAMES[shader_refl.stages_vector[i]]));
				break;
			}

			if (!smolv::Decode(smolv_input, smolv_input_size, decoded_spirv.ptrw(), decoded_spirv.size())) {
				error_text = vformat("Malformed smolv input on shader stage %s.", String(SHADER_STAGE_NAMES[shader_refl.stages_vector[i]]));
				break;
			}
		} else {
			decoded_spirv.resize(smolv_input_size);
			memcpy(decoded_spirv.ptrw(), smolv_input, decoded_spirv.size());
		}

		shader_info.original_stage_size.push_back(decoded_spirv.size());

		if (use_respv) {
			const bool inline_data = store_respv || (RESPV_ONLY_INLINE_SHADERS_WITH_SPEC_CONSTANTS == 0);
			respv::Shader respv_shader(decoded_spirv.ptr(), decoded_spirv.size(), inline_data);
			if (respv_shader.empty()) {
#if RESPV_VERBOSE
				print_line("re-spirv failed to parse the shader, skipping optimization.");
#endif
				if (store_respv) {
					shader_info.respv_stage_shaders.push_back(respv::Shader());
				}
			} else if (store_respv) {
				shader_info.respv_stage_shaders.push_back(respv_shader);
			} else {
				std::vector<uint8_t> respv_optimized_data;
				if (respv::Optimizer::run(respv_shader, nullptr, 0, respv_optimized_data)) {
#if RESPV_VERBOSE
					print_line(vformat("re-spirv transformed the shader from %d bytes to %d bytes.", decoded_spirv.size(), respv_optimized_data.size()));
#endif
					decoded_spirv.resize(respv_optimized_data.size());
					memcpy(decoded_spirv.ptrw(), respv_optimized_data.data(), respv_optimized_data.size());
				} else {
#if RESPV_VERBOSE
					print_line("re-spirv failed to optimize the shader.");
#endif
				}
			}
		}

#if RECORD_PIPELINE_STATISTICS
		shader_info.spirv_stage_bytes.push_back(decoded_spirv);
#endif

		if (shader_refl.stages_vector[i] == SHADER_STAGE_COMPUTE) {
			_scan_compute_spirv_subgroup_metadata(decoded_spirv.ptr(), decoded_spirv.size(), shader_info.compute_local_size, shader_info.uses_subgroup_ops);
		}

		VkShaderModuleCreateInfo shader_module_create_info = {};
		shader_module_create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		shader_module_create_info.codeSize = decoded_spirv.size();
		shader_module_create_info.pCode = (const uint32_t *)(decoded_spirv.ptr());

		POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_LOCK
		res = vkCreateShaderModule(vk_device, &shader_module_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE), &vk_module);
		POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_UNLOCK

		if (res != VK_SUCCESS) {
			error_text = vformat("Error (%d) creating module for shader stage %s.", res, String(SHADER_STAGE_NAMES[shader_refl.stages_vector[i]]));
			break;
		}

		VkPipelineShaderStageCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		create_info.stage = RD_STAGE_TO_VK_SHADER_STAGE_BITS[shader_refl.stages_vector[i]];
		create_info.module = vk_module;
		create_info.pName = "main";
		shader_info.vk_stages_create_info.push_back(create_info);
	}

	// Descriptor sets.
	if (error_text.is_empty()) {
		// For Adreno 5XX driver bug.
		VkDescriptorSetLayoutBinding placeholder_binding = {};
		placeholder_binding.binding = 0;
		placeholder_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		placeholder_binding.descriptorCount = 1;
		placeholder_binding.stageFlags = VK_SHADER_STAGE_ALL;

		for (uint32_t i = 0; i < shader_refl.uniform_sets.size(); i++) {
			// Empty ones are fine if they were not used according to spec (binding count will be 0).
			VkDescriptorSetLayoutCreateInfo layout_create_info = {};
			layout_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			layout_create_info.bindingCount = vk_set_bindings[i].size();
			layout_create_info.pBindings = vk_set_bindings[i].ptr();

			// ...not so fine on Adreno 5XX.
			if (adreno_5xx_empty_descriptor_set_layout_workaround && layout_create_info.bindingCount == 0) {
				layout_create_info.bindingCount = 1;
				layout_create_info.pBindings = &placeholder_binding;
			}

			VkDescriptorSetLayout layout = VK_NULL_HANDLE;
			res = _acquire_descriptor_set_layout(layout_create_info, layout);
			if (res != VK_SUCCESS) {
				error_text = vformat("Error (%d) creating descriptor set layout for set %d.", res, i);
				break;
			}

			shader_info.vk_descriptor_set_layouts.push_back(layout);
		}
	}

	if (error_text.is_empty()) {
		// Pipeline layout.
		res = _acquire_pipeline_layout(shader_info.vk_descriptor_set_layouts.ptr(), shader_info.vk_descriptor_set_layouts.size(), shader_info.vk_push_constant_stages, shader_refl.push_constant_size, shader_info.vk_pipeline_layout);
		if (res != VK_SUCCESS) {
			error_text = vformat("Couldn't create Vulkan pipeline layout (VkResult error %d).", res);
		}
	}

	if (!error_text.is_empty()) {
		// Clean up if failed. Descriptor set layouts are device-lifetime pooled.
		for (uint32_t i = 0; i < shader_info.vk_stages_create_info.size(); i++) {
			vkDestroyShaderModule(vk_device, shader_info.vk_stages_create_info[i].module, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE));
		}

		ERR_FAIL_V_MSG(ShaderID(), error_text);
	}

	// Bookkeep.
	ShaderInfo *shader_info_ptr = VersatileResource::allocate<ShaderInfo>(resources_allocator);
	*shader_info_ptr = shader_info;
#ifdef ANDROID_ENABLED
	if (!shader_info_ptr->respv_stage_shaders.is_empty()) {
		bool has_non_empty_respv = false;
		for (uint32_t i = 0; i < shader_info_ptr->respv_stage_shaders.size(); i++) {
			if (!shader_info_ptr->respv_stage_shaders[i].empty()) {
				has_non_empty_respv = true;
				break;
			}
		}
		if (has_non_empty_respv) {
			std::unique_lock<std::shared_mutex> respv_lock(respv_shaders_mutex);
			respv_tracked_shaders.insert(shader_info_ptr);
		}
	}
#endif
	return ShaderID(shader_info_ptr);
}

void RenderingDeviceDriverVulkan::_prewarm_compute_container_sync(const Ref<RenderingShaderContainer> &p_shader_container) {
	if (p_shader_container.is_null() || prewarm_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
	VkPipelineCache vk_cache = cache_guard.vk_cache;
	if (vk_cache == VK_NULL_HANDLE) {
		return;
	}

	ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	if (shader_refl.stages_vector.size() != 1 ||
			shader_refl.stages_vector[0] != SHADER_STAGE_COMPUTE ||
			!shader_refl.specialization_constants.is_empty() ||
			p_shader_container->shaders.size() != 1) {
		return;
	}
	if (shader_refl.uniform_sets.size() > physical_device_properties.limits.maxBoundDescriptorSets ||
			shader_refl.push_constant_size > physical_device_properties.limits.maxPushConstantsSize) {
		return;
	}

	const RenderingShaderContainer::Shader &shader = p_shader_container->shaders[0];
	Vector<uint8_t> decompressed_code;
	PackedByteArray decoded_spirv;
	const bool requires_decompression = (shader.code_decompressed_size > 0);
	if (requires_decompression) {
		decompressed_code.resize(shader.code_decompressed_size);
		if (!p_shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size())) {
			return;
		}
	}
	const uint8_t *smolv_input = requires_decompression ? decompressed_code.ptr() : shader.code_compressed_bytes.ptr();
	uint32_t smolv_input_size = requires_decompression ? decompressed_code.size() : shader.code_compressed_bytes.size();
	if (shader.code_compression_flags & RenderingShaderContainerVulkan::COMPRESSION_FLAG_SMOLV) {
		decoded_spirv.resize(smolv::GetDecodedBufferSize(smolv_input, smolv_input_size));
		if (decoded_spirv.is_empty() || !smolv::Decode(smolv_input, smolv_input_size, decoded_spirv.ptrw(), decoded_spirv.size())) {
			return;
		}
	} else {
		decoded_spirv.resize(smolv_input_size);
		memcpy(decoded_spirv.ptrw(), smolv_input, decoded_spirv.size());
	}

	const bool use_respv = (RESPV_ENABLED == 1) && !adreno_8xx_disable_respv_workaround && !shader_container_format.get_debug_info_enabled();
	if (use_respv) {
		const bool inline_data = (RESPV_ONLY_INLINE_SHADERS_WITH_SPEC_CONSTANTS == 0);
		respv::Shader respv_shader(decoded_spirv.ptr(), decoded_spirv.size(), inline_data);
		if (!respv_shader.empty()) {
			std::vector<uint8_t> respv_optimized_data;
			if (respv::Optimizer::run(respv_shader, nullptr, 0, respv_optimized_data)) {
				decoded_spirv.resize(respv_optimized_data.size());
				memcpy(decoded_spirv.ptrw(), respv_optimized_data.data(), respv_optimized_data.size());
			}
		}
	}

	if (prewarm_tearing_down.load(std::memory_order_acquire)) {
		return;
	}

	uint32_t compute_local_size[3] = { 0, 0, 0 };
	bool uses_subgroup_ops = false;
	_scan_compute_spirv_subgroup_metadata(decoded_spirv.ptr(), decoded_spirv.size(), compute_local_size, uses_subgroup_ops);

	VkShaderModuleCreateInfo module_ci = {};
	module_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_ci.codeSize = decoded_spirv.size();
	module_ci.pCode = reinterpret_cast<const uint32_t *>(decoded_spirv.ptr());
	VkShaderModule vk_module = VK_NULL_HANDLE;
	if (vkCreateShaderModule(vk_device, &module_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE), &vk_module) != VK_SUCCESS) {
		return;
	}

	LocalVector<VkDescriptorSetLayout> set_layouts;
	set_layouts.reserve(shader_refl.uniform_sets.size());
	VkDescriptorSetLayoutBinding placeholder_binding = {};
	placeholder_binding.binding = 0;
	placeholder_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	placeholder_binding.descriptorCount = 1;
	placeholder_binding.stageFlags = VK_SHADER_STAGE_ALL;

	bool ok = true;
	for (uint32_t i = 0; i < shader_refl.uniform_sets.size(); i++) {
		LocalVector<VkDescriptorSetLayoutBinding> bindings;
		bindings.reserve(shader_refl.uniform_sets[i].size());
		for (uint32_t j = 0; j < shader_refl.uniform_sets[i].size(); j++) {
			const ShaderUniform &uniform = shader_refl.uniform_sets[i][j];
			VkDescriptorSetLayoutBinding b = {};
			b.binding = uniform.binding;
			b.descriptorCount = 1;
			for (uint32_t k = 0; k < SHADER_STAGE_MAX; k++) {
				if ((uniform.stages.has_flag(ShaderStage(1U << k)))) {
					b.stageFlags |= RD_STAGE_TO_VK_SHADER_STAGE_BITS[k];
				}
			}
			switch (uniform.type) {
				case UNIFORM_TYPE_SAMPLER:
					b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
					b.descriptorCount = uniform.length;
					break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE:
					b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					b.descriptorCount = uniform.length;
					break;
				case UNIFORM_TYPE_TEXTURE:
					b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
					b.descriptorCount = uniform.length;
					break;
				case UNIFORM_TYPE_IMAGE:
					b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
					b.descriptorCount = uniform.length;
					break;
				case UNIFORM_TYPE_TEXTURE_BUFFER:
					b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
					b.descriptorCount = uniform.length;
					break;
				case UNIFORM_TYPE_IMAGE_BUFFER:
					b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
					break;
				case UNIFORM_TYPE_UNIFORM_BUFFER:
					b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
					break;
				case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
					b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
					break;
				case UNIFORM_TYPE_STORAGE_BUFFER:
					b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
					break;
				case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC:
					b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
					break;
				case UNIFORM_TYPE_INPUT_ATTACHMENT:
					b.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
					break;
				case UNIFORM_TYPE_ACCELERATION_STRUCTURE:
					b.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
					break;
				default:
					ok = false;
					break;
			}
			if (!ok) {
				break;
			}
			bindings.push_back(b);
		}
		if (!ok) {
			break;
		}
		VkDescriptorSetLayoutCreateInfo dsl_ci = {};
		dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dsl_ci.bindingCount = bindings.size();
		dsl_ci.pBindings = bindings.ptr();
		if (adreno_5xx_empty_descriptor_set_layout_workaround && dsl_ci.bindingCount == 0) {
			dsl_ci.bindingCount = 1;
			dsl_ci.pBindings = &placeholder_binding;
		}
		VkDescriptorSetLayout layout = VK_NULL_HANDLE;
		if (_acquire_descriptor_set_layout(dsl_ci, layout) != VK_SUCCESS) {
			ok = false;
			break;
		}
		set_layouts.push_back(layout);
	}

	VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
	if (ok) {
		VkShaderStageFlags pc_stages = 0;
		for (uint32_t i = 0; i < SHADER_STAGE_MAX; i++) {
			if (shader_refl.push_constant_stages.has_flag((ShaderStage)(1 << i))) {
				pc_stages |= RD_STAGE_TO_VK_SHADER_STAGE_BITS[i];
			}
		}
		if (_acquire_pipeline_layout(set_layouts.ptr(), set_layouts.size(), pc_stages, shader_refl.push_constant_size, pipeline_layout) != VK_SUCCESS) {
			ok = false;
		}
	}

	if (ok && !prewarm_tearing_down.load(std::memory_order_acquire)) {
		VkComputePipelineCreateInfo cp_ci = {};
		cp_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cp_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cp_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cp_ci.stage.module = vk_module;
		cp_ci.stage.pName = "main";
		VkPipelineShaderStageRequiredSubgroupSizeCreateInfo req_sg_info = {};
		_apply_compute_subgroup_size_control(compute_local_size, uses_subgroup_ops, cp_ci.stage, req_sg_info);
		cp_ci.layout = pipeline_layout;
		VkPipeline tmp_pipeline = VK_NULL_HANDLE;
		bool prewarm_cache_hit = false;
		// Serialize BOTH the cache-control probe AND miss compilation against the
		// shared VkPipelineCache on drivers with serialize_pipeline_compiles (Adreno/Mali/PowerVR)
		// so concurrent probe + compile calls never deadlock inside the vendor cache lock.
		const bool lock_vendor = serialize_pipeline_compiles;
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.lock();
		}
		if (pipeline_cache_control_support) {
			VkComputePipelineCreateInfo probe_ci = cp_ci;
			probe_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
			QA_PIPELINE_SCOPE(qa_probe, "vk/prewarmProbe");
			VkResult probe_err = vkCreateComputePipelines(vk_device, vk_cache, 1, &probe_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &tmp_pipeline);
			if (probe_err == VK_SUCCESS && tmp_pipeline != VK_NULL_HANDLE) {
				prewarm_cache_hit = true;
				pipeline_cache_hits.fetch_add(1u, std::memory_order_relaxed);
				vkDestroyPipeline(vk_device, tmp_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
				tmp_pipeline = VK_NULL_HANDLE;
			} else {
				tmp_pipeline = VK_NULL_HANDLE;
			}
		}
		if (!prewarm_cache_hit) {
			pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
			active_pipeline_compiles.fetch_add(1u, std::memory_order_acq_rel);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t0 = _android_pipeline_ticks_usec();
#endif
			QA_PIPELINE_SCOPE(qa_prewarm, "vk/prewarmCreate");
			VkResult prewarm_err = vkCreateComputePipelines(vk_device, vk_cache, 1, &cp_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &tmp_pipeline);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t1 = _android_pipeline_ticks_usec();
			_android_maybe_purge_vendor_compiler_heap(compile_t1 >= compile_t0 ? (compile_t1 - compile_t0) : 0u);
#endif
			active_pipeline_compiles.fetch_sub(1u, std::memory_order_acq_rel);
			if (prewarm_err == VK_SUCCESS && tmp_pipeline != VK_NULL_HANDLE) {
				prewarm_dirty_pipelines.fetch_add(1u, std::memory_order_release);
				vkDestroyPipeline(vk_device, tmp_pipeline, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
			}
		}
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.unlock();
		}
	}

	vkDestroyShaderModule(vk_device, vk_module, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE));
}

void RenderingDeviceDriverVulkan::_prewarm_compute_task(void *p_userdata) {
	PrewarmTaskData *data = static_cast<PrewarmTaskData *>(p_userdata);
	if (data != nullptr) {
		if (data->driver != nullptr) {
			data->driver->_prewarm_compute_container_sync(data->container);
		}
		memdelete(data);
	}
}

void RenderingDeviceDriverVulkan::_join_prewarm_tasks() {
	prewarm_tearing_down.store(true, std::memory_order_release);
	LocalVector<WorkerThreadPool::TaskID> tasks_to_join;
	{
		MutexLock lock(prewarm_mutex);
		tasks_to_join = std::move(prewarm_tasks);
		prewarmed_container_hashes.clear();
	}
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	if (pool != nullptr) {
		for (uint32_t i = 0; i < tasks_to_join.size(); i++) {
			if (tasks_to_join[i] != WorkerThreadPool::INVALID_TASK_ID) {
				pool->wait_for_task_completion(tasks_to_join[i]);
			}
		}
	}
}

Error RenderingDeviceDriverVulkan::shader_prewarm_container_async(const Ref<RenderingShaderContainer> &p_shader_container, bool p_wait_ready) {
	if (p_shader_container.is_null() || prewarm_tearing_down.load(std::memory_order_acquire)) {
		return ERR_INVALID_PARAMETER;
	}
	{
		MutexLock cache_lock(pipeline_cache_mutex);
		if (pipelines_cache.vk_cache == VK_NULL_HANDLE) {
			return ERR_UNAVAILABLE;
		}
	}
	ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	if (shader_refl.stages_vector.size() != 1 ||
			shader_refl.stages_vector[0] != SHADER_STAGE_COMPUTE ||
			!shader_refl.specialization_constants.is_empty() ||
			p_shader_container->shaders.size() != 1) {
		return ERR_UNAVAILABLE;
	}
	const RenderingShaderContainer::Shader &stage = p_shader_container->shaders[0];
	const uint64_t container_hash = hash_murmur3_buffer(stage.code_compressed_bytes.ptr(), stage.code_compressed_bytes.size());
	{
		MutexLock lock(prewarm_mutex);
		// Reap already-completed tasks so the task vector stays bounded.
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (pool != nullptr) {
			uint32_t dst = 0;
			for (uint32_t i = 0; i < prewarm_tasks.size(); i++) {
				if (pool->is_task_completed(prewarm_tasks[i])) {
					pool->wait_for_task_completion(prewarm_tasks[i]);
				} else {
					prewarm_tasks[dst++] = prewarm_tasks[i];
				}
			}
			prewarm_tasks.resize(dst);
		}
		if (prewarmed_container_hashes.has(container_hash)) {
			return OK;
		}
		if (prewarmed_container_hashes.size() >= 1024) {
			prewarmed_container_hashes.clear();
		}
		prewarmed_container_hashes.insert(container_hash);
	}
#ifdef ANDROID_ENABLED
	// On Android (Adreno libllvm-qgl & Mali cmpbe_v2), NEVER fan out compute pipeline
	// prewarm onto Godot's 8 persistent WorkerThreadPool threads: those threads never
	// exit, permanently pinning 8x 150-250 MB per-thread LLVM/Scudo arenas (~1.2-1.8 GB
	// RSS). Executing directly on the caller's ephemeral NativeUnitCompilePool worker
	// keeps QGLC/cmpbe_v2 confined to ephemeral workers that retire & release their
	// TLS/Scudo arenas cleanly after boot.
	(void)p_wait_ready;
	_prewarm_compute_container_sync(p_shader_container);
	return OK;
#else
	if (p_wait_ready || WorkerThreadPool::get_singleton() == nullptr) {
		_prewarm_compute_container_sync(p_shader_container);
		return OK;
	}
#endif
	PrewarmTaskData *task_data = memnew(PrewarmTaskData);
	task_data->driver = this;
	task_data->container = p_shader_container;
	WorkerThreadPool::TaskID tid = WorkerThreadPool::get_singleton()->add_native_task(
			&_prewarm_compute_task, task_data, false, "VulkanComputePrewarm");
	if (tid == WorkerThreadPool::INVALID_TASK_ID) {
		memdelete(task_data);
		return ERR_CANT_CREATE;
	}
	{
		MutexLock lock(prewarm_mutex);
		prewarm_tasks.push_back(tid);
	}
	return OK;
}

void RenderingDeviceDriverVulkan::shader_free(ShaderID p_shader) {
	ShaderInfo *shader_info = (ShaderInfo *)p_shader.id;

#ifdef ANDROID_ENABLED
	{
		std::unique_lock<std::shared_mutex> respv_lock(respv_shaders_mutex);
		respv_tracked_shaders.erase(shader_info);
	}
#endif

	// Descriptor set layouts and pipeline layouts are device-lifetime pooled and destroyed in ~RenderingDeviceDriverVulkan().
	shader_destroy_modules(p_shader);

	VersatileResource::free(resources_allocator, shader_info);
}

void RenderingDeviceDriverVulkan::shader_destroy_modules(ShaderID p_shader) {
	ShaderInfo *si = (ShaderInfo *)p_shader.id;

	for (uint32_t i = 0; i < si->vk_stages_create_info.size(); i++) {
		if (si->vk_stages_create_info[i].module) {
			vkDestroyShaderModule(vk_device, si->vk_stages_create_info[i].module,
					VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE));
			si->vk_stages_create_info[i].module = VK_NULL_HANDLE;
		}
	}
	si->vk_stages_create_info.clear();
}

/*********************/
/**** UNIFORM SET ****/
/*********************/
VkDescriptorPool RenderingDeviceDriverVulkan::_descriptor_set_pool_create(const DescriptorSetPoolKey &p_key, bool p_linear_pool) {
	// Here comes more vulkan API strangeness.
	VkDescriptorPoolSize *vk_sizes = ALLOCA_ARRAY(VkDescriptorPoolSize, UNIFORM_TYPE_MAX);
	uint32_t vk_sizes_count = 0;
	{
		VkDescriptorPoolSize *curr_vk_size = vk_sizes;
		if (p_key.uniform_type[UNIFORM_TYPE_SAMPLER]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_SAMPLER;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_SAMPLER] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_SAMPLER_WITH_TEXTURE]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_SAMPLER_WITH_TEXTURE] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_TEXTURE]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_TEXTURE] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_IMAGE]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_IMAGE] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_TEXTURE_BUFFER] || p_key.uniform_type[UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
			curr_vk_size->descriptorCount = (p_key.uniform_type[UNIFORM_TYPE_TEXTURE_BUFFER] + p_key.uniform_type[UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER]) * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_IMAGE_BUFFER]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_IMAGE_BUFFER] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_UNIFORM_BUFFER]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_UNIFORM_BUFFER] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_STORAGE_BUFFER]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_STORAGE_BUFFER] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_INPUT_ATTACHMENT]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_INPUT_ATTACHMENT] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		if (p_key.uniform_type[UNIFORM_TYPE_ACCELERATION_STRUCTURE]) {
			*curr_vk_size = {};
			curr_vk_size->type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
			curr_vk_size->descriptorCount = p_key.uniform_type[UNIFORM_TYPE_ACCELERATION_STRUCTURE] * max_descriptor_sets_per_pool;
			curr_vk_size++;
			vk_sizes_count++;
		}
		DEV_ASSERT(vk_sizes_count <= UNIFORM_TYPE_MAX);
	}

	VkDescriptorPoolCreateInfo descriptor_set_pool_create_info = {};
	descriptor_set_pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	if (linear_descriptor_pools_enabled && p_linear_pool) {
		descriptor_set_pool_create_info.flags = 0;
	} else {
		descriptor_set_pool_create_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; // Can't think how somebody may NOT need this flag.
	}
	descriptor_set_pool_create_info.maxSets = max_descriptor_sets_per_pool;
	descriptor_set_pool_create_info.poolSizeCount = vk_sizes_count;
	descriptor_set_pool_create_info.pPoolSizes = vk_sizes;

	VkDescriptorPool vk_pool = VK_NULL_HANDLE;
	VkResult res = vkCreateDescriptorPool(vk_device, &descriptor_set_pool_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_POOL), &vk_pool);
	if (res) {
		ERR_FAIL_COND_V_MSG(res, VK_NULL_HANDLE, vformat("Couldn't create Vulkan descriptor pool (VkResult error %d).", res));
	}

	return vk_pool;
}

void RenderingDeviceDriverVulkan::_descriptor_set_pool_unreference(DescriptorSetPools::Iterator p_pool_sets_it, VkDescriptorPool p_vk_descriptor_pool, int p_linear_pool_index) {
	HashMap<VkDescriptorPool, uint32_t>::Iterator pool_rcs_it = p_pool_sets_it->value.find(p_vk_descriptor_pool);
	pool_rcs_it->value--;
	if (pool_rcs_it->value == 0) {
		// Keep 1 warm empty non-linear descriptor pool per key to avoid create/destroy thrash during particle bursts.
		const bool keep_warm = !(linear_descriptor_pools_enabled && p_linear_pool_index >= 0) && p_pool_sets_it->value.size() == 1;
		if (keep_warm) {
			return;
		}
		vkDestroyDescriptorPool(vk_device, p_vk_descriptor_pool, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_POOL));
		p_pool_sets_it->value.erase(p_vk_descriptor_pool);
		if (p_pool_sets_it->value.is_empty()) {
			if (linear_descriptor_pools_enabled && p_linear_pool_index >= 0) {
				linear_descriptor_set_pools[p_linear_pool_index].remove(p_pool_sets_it);
			} else {
				descriptor_set_pools.remove(p_pool_sets_it);
			}
		}
	}
}

RDD::UniformSetID RenderingDeviceDriverVulkan::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	MutexLock descriptor_lock(descriptor_set_mutex);
	ERR_FAIL_COND_V(p_uniforms.size() > 0 && !p_uniforms.ptr(), UniformSetID());
	if (!linear_descriptor_pools_enabled) {
		p_linear_pool_index = -1;
	}
	DescriptorSetPoolKey pool_key;

	// We first gather dynamic arrays in a local array because TightLocalVector's
	// growth is not efficient when the number of elements is unknown.
	const BufferInfo *dynamic_buffers[MAX_DYNAMIC_BUFFERS];
	uint32_t num_dynamic_buffers = 0u;

	// Immutable samplers will be skipped so we need to track the number of vk_writes used.
	VkWriteDescriptorSet *vk_writes = ALLOCA_ARRAY(VkWriteDescriptorSet, p_uniforms.size());
	uint32_t writes_amount = 0;
	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		const BoundUniform &uniform = p_uniforms[i];

		vk_writes[writes_amount] = {};
		vk_writes[writes_amount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;

		bool add_write = true;
		uint32_t num_descriptors = 1;

		switch (uniform.type) {
			case UNIFORM_TYPE_SAMPLER: {
				num_descriptors = uniform.ids.size();

				if (uniform.immutable_sampler && immutable_samplers_enabled) {
					add_write = false;
				} else {
					VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);

					for (uint32_t j = 0; j < num_descriptors; j++) {
						vk_img_infos[j] = {};
						vk_img_infos[j].sampler = (VkSampler)uniform.ids[j].id;
						vk_img_infos[j].imageView = VK_NULL_HANDLE;
						vk_img_infos[j].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					}

					vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
					vk_writes[writes_amount].pImageInfo = vk_img_infos;
				}
			} break;
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				num_descriptors = uniform.ids.size() / 2;
				VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);

				for (uint32_t j = 0; j < num_descriptors; j++) {
#ifdef DEBUG_ENABLED
					if (((const TextureInfo *)uniform.ids[j * 2 + 1].id)->transient) {
						ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT texture must not be used for sampling in a shader.");
					}
#endif
					vk_img_infos[j] = {};
					vk_img_infos[j].sampler = (VkSampler)uniform.ids[j * 2 + 0].id;
					vk_img_infos[j].imageView = ((const TextureInfo *)uniform.ids[j * 2 + 1].id)->vk_view;
					vk_img_infos[j].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				vk_writes[writes_amount].pImageInfo = vk_img_infos;
			} break;
			case UNIFORM_TYPE_TEXTURE: {
				num_descriptors = uniform.ids.size();
				VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);

				for (uint32_t j = 0; j < num_descriptors; j++) {
#ifdef DEBUG_ENABLED
					if (((const TextureInfo *)uniform.ids[j].id)->transient) {
						ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT texture must not be used for sampling in a shader.");
					}
#endif
					vk_img_infos[j] = {};
					vk_img_infos[j].imageView = ((const TextureInfo *)uniform.ids[j].id)->vk_view;
					vk_img_infos[j].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
				vk_writes[writes_amount].pImageInfo = vk_img_infos;
			} break;
			case UNIFORM_TYPE_IMAGE: {
				num_descriptors = uniform.ids.size();
				VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);

				for (uint32_t j = 0; j < num_descriptors; j++) {
#ifdef DEBUG_ENABLED
					if (((const TextureInfo *)uniform.ids[j].id)->transient) {
						ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT texture must not be used for sampling in a shader.");
					}
#endif
					vk_img_infos[j] = {};
					vk_img_infos[j].imageView = ((const TextureInfo *)uniform.ids[j].id)->vk_view;
					vk_img_infos[j].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
				vk_writes[writes_amount].pImageInfo = vk_img_infos;
			} break;
			case UNIFORM_TYPE_TEXTURE_BUFFER: {
				num_descriptors = uniform.ids.size();
				VkDescriptorBufferInfo *vk_buf_infos = ALLOCA_ARRAY(VkDescriptorBufferInfo, num_descriptors);
				VkBufferView *vk_buf_views = ALLOCA_ARRAY(VkBufferView, num_descriptors);

				for (uint32_t j = 0; j < num_descriptors; j++) {
					const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[j].id;
					vk_buf_infos[j] = {};
					vk_buf_infos[j].buffer = buf_info->vk_buffer;
					vk_buf_infos[j].range = buf_info->size;

					vk_buf_views[j] = buf_info->vk_view;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
				vk_writes[writes_amount].pBufferInfo = vk_buf_infos;
				vk_writes[writes_amount].pTexelBufferView = vk_buf_views;
			} break;
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				num_descriptors = uniform.ids.size() / 2;
				VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);
				VkDescriptorBufferInfo *vk_buf_infos = ALLOCA_ARRAY(VkDescriptorBufferInfo, num_descriptors);
				VkBufferView *vk_buf_views = ALLOCA_ARRAY(VkBufferView, num_descriptors);

				for (uint32_t j = 0; j < num_descriptors; j++) {
					vk_img_infos[j] = {};
					vk_img_infos[j].sampler = (VkSampler)uniform.ids[j * 2 + 0].id;

					const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[j * 2 + 1].id;
					vk_buf_infos[j] = {};
					vk_buf_infos[j].buffer = buf_info->vk_buffer;
					vk_buf_infos[j].range = buf_info->size;

					vk_buf_views[j] = buf_info->vk_view;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
				vk_writes[writes_amount].pImageInfo = vk_img_infos;
				vk_writes[writes_amount].pBufferInfo = vk_buf_infos;
				vk_writes[writes_amount].pTexelBufferView = vk_buf_views;
			} break;
			case UNIFORM_TYPE_IMAGE_BUFFER: {
				CRASH_NOW_MSG("Unimplemented!"); // TODO.
			} break;
			case UNIFORM_TYPE_UNIFORM_BUFFER: {
				const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[0].id;
				VkDescriptorBufferInfo *vk_buf_info = ALLOCA_SINGLE(VkDescriptorBufferInfo);
				*vk_buf_info = {};
				vk_buf_info->buffer = buf_info->vk_buffer;
				vk_buf_info->range = buf_info->size;

				ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
						"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER instead of UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC.");

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
				vk_writes[writes_amount].pBufferInfo = vk_buf_info;
			} break;
			case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
				const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[0].id;
				VkDescriptorBufferInfo *vk_buf_info = ALLOCA_SINGLE(VkDescriptorBufferInfo);
				*vk_buf_info = {};
				vk_buf_info->buffer = buf_info->vk_buffer;
				vk_buf_info->range = buf_info->size;

				ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
						"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC instead of UNIFORM_TYPE_UNIFORM_BUFFER.");
				ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
						"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

				dynamic_buffers[num_dynamic_buffers++] = buf_info;
				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				vk_writes[writes_amount].pBufferInfo = vk_buf_info;
			} break;
			case UNIFORM_TYPE_STORAGE_BUFFER: {
				const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[0].id;
				VkDescriptorBufferInfo *vk_buf_info = ALLOCA_SINGLE(VkDescriptorBufferInfo);
				*vk_buf_info = {};
				vk_buf_info->buffer = buf_info->vk_buffer;
				vk_buf_info->range = buf_info->size;

				ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
						"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER instead of UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC.");

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				vk_writes[writes_amount].pBufferInfo = vk_buf_info;
			} break;
			case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				const BufferInfo *buf_info = (const BufferInfo *)uniform.ids[0].id;
				VkDescriptorBufferInfo *vk_buf_info = ALLOCA_SINGLE(VkDescriptorBufferInfo);
				*vk_buf_info = {};
				vk_buf_info->buffer = buf_info->vk_buffer;
				vk_buf_info->range = buf_info->size;

				ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
						"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC instead of UNIFORM_TYPE_STORAGE_BUFFER.");
				ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
						"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

				dynamic_buffers[num_dynamic_buffers++] = buf_info;
				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
				vk_writes[writes_amount].pBufferInfo = vk_buf_info;
			} break;
			case UNIFORM_TYPE_INPUT_ATTACHMENT: {
				num_descriptors = uniform.ids.size();
				VkDescriptorImageInfo *vk_img_infos = ALLOCA_ARRAY(VkDescriptorImageInfo, num_descriptors);

				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					const TextureInfo *tex_info = (const TextureInfo *)uniform.ids[j].id;
					vk_img_infos[j] = {};
					vk_img_infos[j].imageView = tex_info->vk_view;
					const bool is_depth_stencil = (tex_info->vk_view_create_info.subresourceRange.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
					vk_img_infos[j].imageLayout = is_depth_stencil ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
				vk_writes[writes_amount].pImageInfo = vk_img_infos;
			} break;
			case UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
				const AccelerationStructureInfo *accel_info = (const AccelerationStructureInfo *)uniform.ids[0].id;
				VkWriteDescriptorSetAccelerationStructureKHR *acceleration_structure_write = ALLOCA_SINGLE(VkWriteDescriptorSetAccelerationStructureKHR);
				*acceleration_structure_write = {};
				acceleration_structure_write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
				acceleration_structure_write->accelerationStructureCount = 1;
				acceleration_structure_write->pAccelerationStructures = &accel_info->vk_acceleration_structure;

				vk_writes[writes_amount].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
				vk_writes[writes_amount].pNext = acceleration_structure_write;
			} break;
			default: {
				DEV_ASSERT(false);
			}
		}

		if (add_write) {
			vk_writes[writes_amount].dstBinding = uniform.binding;
			vk_writes[writes_amount].descriptorCount = num_descriptors;
			writes_amount++;
		}

		ERR_FAIL_COND_V_MSG(pool_key.uniform_type[uniform.type] == MAX_UNIFORM_POOL_ELEMENT, UniformSetID(), "Uniform set reached the limit of bindings for the same type (" + itos(MAX_UNIFORM_POOL_ELEMENT) + ").");
		pool_key.uniform_type[uniform.type] += num_descriptors;
	}

	bool linear_pool = p_linear_pool_index >= 0;
	DescriptorSetPools::Iterator pool_sets_it = linear_pool ? linear_descriptor_set_pools[p_linear_pool_index].find(pool_key) : descriptor_set_pools.find(pool_key);
	if (!pool_sets_it) {
		if (linear_pool) {
			pool_sets_it = linear_descriptor_set_pools[p_linear_pool_index].insert(pool_key, HashMap<VkDescriptorPool, uint32_t>());
		} else {
			pool_sets_it = descriptor_set_pools.insert(pool_key, HashMap<VkDescriptorPool, uint32_t>());
		}
	}

	VkDescriptorSetAllocateInfo descriptor_set_allocate_info = {};
	descriptor_set_allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	descriptor_set_allocate_info.descriptorSetCount = 1;
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	descriptor_set_allocate_info.pSetLayouts = &shader_info->vk_descriptor_set_layouts[p_set_index];

	VkDescriptorSet vk_descriptor_set = VK_NULL_HANDLE;
	for (KeyValue<VkDescriptorPool, uint32_t> &E : pool_sets_it->value) {
		if (E.value < max_descriptor_sets_per_pool) {
			descriptor_set_allocate_info.descriptorPool = E.key;
			VkResult res = vkAllocateDescriptorSets(vk_device, &descriptor_set_allocate_info, &vk_descriptor_set);

			// Break early on success.
			if (res == VK_SUCCESS) {
				break;
			}

			// "Fragmented pool" and "out of memory pool" errors are handled by creating more pools. Any other error is unexpected.
			if (res != VK_ERROR_FRAGMENTED_POOL && res != VK_ERROR_OUT_OF_POOL_MEMORY) {
				last_uniform_set_create_error = (res == VK_ERROR_OUT_OF_HOST_MEMORY || res == VK_ERROR_OUT_OF_DEVICE_MEMORY) ? ERR_OUT_OF_MEMORY : ERR_CANT_CREATE;
				ERR_FAIL_V_MSG(UniformSetID(), vformat("Couldn't allocate Vulkan descriptor sets (VkResult error %d).", res));
			}
		}
	}

	// Create a new pool when no allocations could be made from the existing pools.
	if (vk_descriptor_set == VK_NULL_HANDLE) {
		descriptor_set_allocate_info.descriptorPool = _descriptor_set_pool_create(pool_key, linear_pool);
		VkResult res = vkAllocateDescriptorSets(vk_device, &descriptor_set_allocate_info, &vk_descriptor_set);

		// All errors are unexpected at this stage.
		if (res) {
			vkDestroyDescriptorPool(vk_device, descriptor_set_allocate_info.descriptorPool, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_POOL));
			last_uniform_set_create_error = (res == VK_ERROR_OUT_OF_HOST_MEMORY || res == VK_ERROR_OUT_OF_DEVICE_MEMORY || res == VK_ERROR_OUT_OF_POOL_MEMORY) ? ERR_OUT_OF_MEMORY : ERR_CANT_CREATE;
			ERR_FAIL_V_MSG(UniformSetID(), vformat("Couldn't allocate Vulkan descriptor sets (VkResult error %d).", res));
		}
	}

	last_uniform_set_create_error = OK;

	DEV_ASSERT(descriptor_set_allocate_info.descriptorPool != VK_NULL_HANDLE && vk_descriptor_set != VK_NULL_HANDLE);
	pool_sets_it->value[descriptor_set_allocate_info.descriptorPool]++;

	for (uint32_t i = 0; i < writes_amount; i++) {
		vk_writes[i].dstSet = vk_descriptor_set;
	}
	vkUpdateDescriptorSets(vk_device, writes_amount, vk_writes, 0, nullptr);

	// Bookkeep.

	UniformSetInfo *usi = VersatileResource::allocate<UniformSetInfo>(resources_allocator);
	usi->vk_descriptor_set = vk_descriptor_set;
	if (p_linear_pool_index >= 0) {
		usi->vk_linear_descriptor_pool = descriptor_set_allocate_info.descriptorPool;
	} else {
		usi->vk_descriptor_pool = descriptor_set_allocate_info.descriptorPool;
	}
	usi->pool_sets_it = pool_sets_it;
	usi->dynamic_buffers.resize(num_dynamic_buffers);
	for (uint32_t i = 0u; i < num_dynamic_buffers; ++i) {
		usi->dynamic_buffers[i] = dynamic_buffers[i];
	}

	return UniformSetID(usi);
}

Error RenderingDeviceDriverVulkan::take_last_uniform_set_create_error() {
	MutexLock descriptor_lock(descriptor_set_mutex);
	Error err = last_uniform_set_create_error;
	last_uniform_set_create_error = OK;
	return err;
}

void RenderingDeviceDriverVulkan::uniform_set_free(UniformSetID p_uniform_set) {
	MutexLock descriptor_lock(descriptor_set_mutex);
	UniformSetInfo *usi = (UniformSetInfo *)p_uniform_set.id;
	ERR_FAIL_COND_MSG(usi->qualification_return_unknown, "Descriptor return is unknown and cannot be replayed.");

	if (usi->vk_linear_descriptor_pool) {
		// Nothing to do. All sets are freed at once using vkResetDescriptorPool.
		//
		// We can NOT decrease the reference count (i.e. call _descriptor_set_pool_unreference())
		// because the pool is linear (i.e. the freed set can't be recycled) and further calls to
		// _descriptor_set_pool_find_or_create() need usi->pool_sets_it->value to stay so that we can
		// tell if the pool has ran out of space and we need to create a new pool.
	} else {
		vkFreeDescriptorSets(vk_device, usi->vk_descriptor_pool, 1, &usi->vk_descriptor_set);
		_descriptor_set_pool_unreference(usi->pool_sets_it, usi->vk_descriptor_pool, -1);
	}

	VersatileResource::free(resources_allocator, usi);
}

RenderingDeviceDriver::QualificationDescriptorReturn RenderingDeviceDriverVulkan::qualification_uniform_set_free(UniformSetID p_uniform_set) {
	MutexLock descriptor_lock(descriptor_set_mutex);
	UniformSetInfo *usi = (UniformSetInfo *)p_uniform_set.id;
	if (!usi || usi->vk_linear_descriptor_pool || !usi->vk_descriptor_pool || !usi->vk_descriptor_set) {
		return {};
	}
	if (usi->qualification_return_unknown) {
		return { QualificationDescriptorReturnState::Unknown, int32_t(usi->qualification_return_error) };
	}
	if (qualification_unknown_descriptors == UINT64_MAX) {
		return {};
	}
	VkResult result;
#ifdef TESTS_ENABLED
	++test_descriptor_free_calls;
	if (test_descriptor_free_error != VK_SUCCESS) {
		result = test_descriptor_free_error;
	} else {
		result = vkFreeDescriptorSets(vk_device, usi->vk_descriptor_pool, 1, &usi->vk_descriptor_set);
	}
#else
	result = vkFreeDescriptorSets(vk_device, usi->vk_descriptor_pool, 1, &usi->vk_descriptor_set);
#endif
	if (result != VK_SUCCESS) {
		usi->qualification_return_unknown = true;
		usi->qualification_return_error = result;
		++qualification_unknown_descriptors;
		return { QualificationDescriptorReturnState::Unknown, int32_t(result) };
	}
	_descriptor_set_pool_unreference(usi->pool_sets_it, usi->vk_descriptor_pool, -1);
	VersatileResource::free(resources_allocator, usi);
	return { QualificationDescriptorReturnState::Returned, int32_t(result) };
}

bool RenderingDeviceDriverVulkan::uniform_sets_have_linear_pools() const {
	return linear_descriptor_pools_enabled;
}

uint32_t RenderingDeviceDriverVulkan::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	ERR_FAIL_COND_V(p_set_count > 0 && (!p_uniform_sets.ptr() || p_uniform_sets.size() < p_set_count), 0);
	uint32_t mask = 0u;
	uint32_t shift = 0u;
#ifdef DEV_ENABLED
	uint32_t curr_dynamic_offset = 0u;
#endif

	for (uint32_t i = 0; i < p_set_count; i++) {
		const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[i].id;
		// At this point this assert should already have been validated.
		DEV_ASSERT(curr_dynamic_offset + usi->dynamic_buffers.size() <= MAX_DYNAMIC_BUFFERS);

		for (const BufferInfo *dynamic_buffer : usi->dynamic_buffers) {
			DEV_ASSERT(dynamic_buffer->frame_idx < 16u);
			mask |= dynamic_buffer->frame_idx << shift;
			shift += 4u;
		}
#ifdef DEV_ENABLED
		curr_dynamic_offset += usi->dynamic_buffers.size();
#endif
	}

	return mask;
}

void RenderingDeviceDriverVulkan::linear_uniform_set_pools_reset(int p_linear_pool_index) {
	MutexLock descriptor_lock(descriptor_set_mutex);
	if (linear_descriptor_pools_enabled) {
		DescriptorSetPools &pools_to_reset = linear_descriptor_set_pools[p_linear_pool_index];
		DescriptorSetPools::Iterator curr_pool = pools_to_reset.begin();

		while (curr_pool != pools_to_reset.end()) {
			HashMap<VkDescriptorPool, uint32_t>::Iterator curr_pair = curr_pool->value.begin();
			while (curr_pair != curr_pool->value.end()) {
				vkResetDescriptorPool(vk_device, curr_pair->key, 0);
				curr_pair->value = 0;
				++curr_pair;
			}
			++curr_pool;
		}
	}
}

// ----- COMMANDS -----

void RenderingDeviceDriverVulkan::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
}

/******************/
/**** TRANSFER ****/
/******************/

static_assert(ARRAYS_COMPATIBLE_FIELDWISE(RDD::BufferCopyRegion, VkBufferCopy));

static void _texture_subresource_range_to_vk(const RDD::TextureSubresourceRange &p_subresources, VkImageSubresourceRange *r_vk_subreources) {
	*r_vk_subreources = {};
	r_vk_subreources->aspectMask = (VkImageAspectFlags)p_subresources.aspect;
	r_vk_subreources->baseMipLevel = p_subresources.base_mipmap;
	r_vk_subreources->levelCount = p_subresources.mipmap_count;
	r_vk_subreources->baseArrayLayer = p_subresources.base_layer;
	r_vk_subreources->layerCount = p_subresources.layer_count;
}

static void _texture_subresource_layers_to_vk(const RDD::TextureSubresourceLayers &p_subresources, VkImageSubresourceLayers *r_vk_subreources) {
	*r_vk_subreources = {};
	r_vk_subreources->aspectMask = (VkImageAspectFlags)p_subresources.aspect;
	r_vk_subreources->mipLevel = p_subresources.mipmap;
	r_vk_subreources->baseArrayLayer = p_subresources.base_layer;
	r_vk_subreources->layerCount = p_subresources.layer_count;
}

static void _buffer_texture_copy_region_to_vk(const RDD::BufferTextureCopyRegion &p_copy_region, uint32_t p_buffer_row_length, VkBufferImageCopy *r_vk_copy_region) {
	*r_vk_copy_region = {};
	r_vk_copy_region->bufferOffset = p_copy_region.buffer_offset;
	r_vk_copy_region->bufferRowLength = p_buffer_row_length;
	r_vk_copy_region->imageSubresource.aspectMask = (VkImageAspectFlags)(1 << p_copy_region.texture_subresource.aspect);
	r_vk_copy_region->imageSubresource.mipLevel = p_copy_region.texture_subresource.mipmap;
	r_vk_copy_region->imageSubresource.baseArrayLayer = p_copy_region.texture_subresource.layer;
	r_vk_copy_region->imageSubresource.layerCount = 1;
	r_vk_copy_region->imageOffset.x = p_copy_region.texture_offset.x;
	r_vk_copy_region->imageOffset.y = p_copy_region.texture_offset.y;
	r_vk_copy_region->imageOffset.z = p_copy_region.texture_offset.z;
	r_vk_copy_region->imageExtent.width = p_copy_region.texture_region_size.x;
	r_vk_copy_region->imageExtent.height = p_copy_region.texture_region_size.y;
	r_vk_copy_region->imageExtent.depth = p_copy_region.texture_region_size.z;
}

static void _texture_copy_region_to_vk(const RDD::TextureCopyRegion &p_copy_region, VkImageCopy *r_vk_copy_region) {
	*r_vk_copy_region = {};
	_texture_subresource_layers_to_vk(p_copy_region.src_subresources, &r_vk_copy_region->srcSubresource);
	r_vk_copy_region->srcOffset.x = p_copy_region.src_offset.x;
	r_vk_copy_region->srcOffset.y = p_copy_region.src_offset.y;
	r_vk_copy_region->srcOffset.z = p_copy_region.src_offset.z;
	_texture_subresource_layers_to_vk(p_copy_region.dst_subresources, &r_vk_copy_region->dstSubresource);
	r_vk_copy_region->dstOffset.x = p_copy_region.dst_offset.x;
	r_vk_copy_region->dstOffset.y = p_copy_region.dst_offset.y;
	r_vk_copy_region->dstOffset.z = p_copy_region.dst_offset.z;
	r_vk_copy_region->extent.width = p_copy_region.size.x;
	r_vk_copy_region->extent.height = p_copy_region.size.y;
	r_vk_copy_region->extent.depth = p_copy_region.size.z;
}

bool RenderingDeviceDriverVulkan::_bda_scratch_upload(CommandBufferInfo *p_cmd_buffer, const void *p_data, uint32_t p_bytes, uint64_t *r_address) {
	if (unlikely(!p_cmd_buffer || !p_cmd_buffer->owner_pool || !p_data || p_bytes == 0u)) {
		return false;
	}
	CommandPool *pool = p_cmd_buffer->owner_pool;
	constexpr uint32_t INITIAL_BDA_SCRATCH_CAPACITY = 256u * 1024u; // 256 KiB initial (grows on demand up to 8 MiB chunk).
	constexpr uint32_t MAX_BDA_SCRATCH_CHUNK_CAPACITY = 8u * 1024u * 1024u; // 8 MiB max single retained chunk per pool.
	constexpr uint64_t MAX_BDA_SCRATCH_FRAME_BYTES = 32ull * 1024ull * 1024ull; // 32 MiB bounded per-frame cap across active + retired chunks.
	if (unlikely(p_bytes > MAX_BDA_SCRATCH_CHUNK_CAPACITY)) {
		return false;
	}
	uint32_t aligned_off = (pool->bda_scratch_offset + 63u) & ~63u;
	const bool need_alloc = (pool->bda_scratch_buffer.id == 0) ||
			(p_bytes > pool->bda_scratch_capacity) ||
			(aligned_off > pool->bda_scratch_capacity - p_bytes);
	if (unlikely(need_alloc)) {
		const uint64_t used_frame_bytes = uint64_t(pool->bda_scratch_capacity) + pool->bda_retired_scratch_bytes;
		if (unlikely(used_frame_bytes >= MAX_BDA_SCRATCH_FRAME_BYTES)) {
			return false;
		}
		const uint64_t remaining_budget = MAX_BDA_SCRATCH_FRAME_BYTES - used_frame_bytes;
		if (unlikely(uint64_t(p_bytes) > remaining_budget)) {
			return false;
		}
		uint32_t next_cap = pool->bda_scratch_capacity > 0u
				? MIN(MAX_BDA_SCRATCH_CHUNK_CAPACITY, pool->bda_scratch_capacity * 2u)
				: INITIAL_BDA_SCRATCH_CAPACITY;
		while (next_cap < p_bytes && next_cap < MAX_BDA_SCRATCH_CHUNK_CAPACITY) {
			next_cap = MIN(MAX_BDA_SCRATCH_CHUNK_CAPACITY, next_cap * 2u);
		}
		if (uint64_t(next_cap) > remaining_budget) {
			next_cap = uint32_t(remaining_budget);
		}
		if (unlikely(next_cap < p_bytes)) {
			return false;
		}
		BufferID buf = buffer_create(
				next_cap,
				BUFFER_USAGE_TRANSFER_FROM_BIT | BUFFER_USAGE_STORAGE_BIT | BUFFER_USAGE_DEVICE_ADDRESS_BIT,
				MEMORY_ALLOCATION_TYPE_CPU,
				UINT64_MAX);
		if (unlikely(!buf.id)) {
			return false;
		}
		uint8_t *mapped = buffer_map(buf);
		const BufferInfo *bi = (const BufferInfo *)buf.id;
		if (unlikely(!mapped || !bi || bi->device_address == 0)) {
			if (mapped) {
				buffer_unmap(buf);
			}
			buffer_free(buf);
			return false;
		}
		if (pool->bda_scratch_buffer.id != 0) {
			// Keep the previous buffer alive until command_pool_reset() so already-recorded
			// commands in this pool still read valid BDA descriptors.
			pool->bda_retired_scratch_buffers.push_back({ pool->bda_scratch_buffer, pool->bda_scratch_mapped });
			pool->bda_retired_scratch_bytes += uint64_t(pool->bda_scratch_capacity);
		}
		pool->bda_scratch_buffer = buf;
		pool->bda_scratch_mapped = mapped;
		pool->bda_scratch_address = bi->device_address;
		pool->bda_scratch_capacity = next_cap;
		pool->bda_scratch_offset = 0;
		aligned_off = 0;
	}
	memcpy(pool->bda_scratch_mapped + aligned_off, p_data, p_bytes);
	const BufferInfo *bi = (const BufferInfo *)pool->bda_scratch_buffer.id;
	vmaFlushAllocation(allocator, bi->allocation.handle, aligned_off, p_bytes);
	pool->bda_scratch_offset = aligned_off + p_bytes;
	*r_address = pool->bda_scratch_address + uint64_t(aligned_off);
	return true;
}

VkBuffer RenderingDeviceDriverVulkan::_get_zero_staging_vk_buffer() {
	const BufferInfo *existing = zero_staging_buffer_info.load(std::memory_order_acquire);
	if (likely(existing != nullptr)) {
		return existing->vk_buffer;
	}
	MutexLock lock(zero_staging_buffer_mutex);
	existing = zero_staging_buffer_info.load(std::memory_order_relaxed);
	if (existing != nullptr) {
		return existing->vk_buffer;
	}
	constexpr uint64_t ZERO_STAGING_BYTES = 64u;
	BufferID buf = buffer_create(
			ZERO_STAGING_BYTES,
			BUFFER_USAGE_TRANSFER_FROM_BIT,
			MEMORY_ALLOCATION_TYPE_CPU,
			UINT64_MAX);
	if (unlikely(!buf.id)) {
		return VK_NULL_HANDLE;
	}
	uint8_t *mapped = buffer_map(buf);
	const BufferInfo *bi = (const BufferInfo *)buf.id;
	if (unlikely(!mapped || !bi || bi->vk_buffer == VK_NULL_HANDLE)) {
		if (mapped) {
			buffer_unmap(buf);
		}
		buffer_free(buf);
		return VK_NULL_HANDLE;
	}
	memset(mapped, 0, ZERO_STAGING_BYTES);
	vmaFlushAllocation(allocator, bi->allocation.handle, 0, ZERO_STAGING_BYTES);
	buffer_unmap(buf);
	zero_staging_buffer = buf;
	zero_staging_buffer_info.store(bi, std::memory_order_release);
	return bi->vk_buffer;
}

void RenderingDeviceDriverVulkan::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	vkCmdFillBuffer(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset, p_size, 0);
}

void RenderingDeviceDriverVulkan::_command_clear_buffer_batch_transfer(CommandBufferID p_cmd_buffer, VectorView<BufferBatchClear> p_clears, bool p_wrap_compute_barriers) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(command_buffer);
	bool any_valid = false;
	for (uint32_t i = 0; i < p_clears.size(); ++i) {
		if (p_clears[i].buffer.id && p_clears[i].size > 0u) {
			any_valid = true;
			break;
		}
	}
	if (!any_valid) {
		return;
	}
	if (p_wrap_compute_barriers) {
		VkMemoryBarrier pre = {};
		pre.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		pre.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 1, &pre, 0, nullptr, 0, nullptr);
	}
	bool any_host_visible_dst = false;
	VkBuffer zero_vk_buf = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < p_clears.size(); ++i) {
		const BufferBatchClear &c = p_clears[i];
		if (!c.buffer.id || c.size == 0u) {
			continue;
		}
		const BufferInfo *buf_info = (const BufferInfo *)c.buffer.id;
		const bool offset_aligned = (c.offset & 3ull) == 0ull;
		const bool size_aligned = (c.size == VK_WHOLE_SIZE) || ((c.size & 3ull) == 0ull);
		if (likely(offset_aligned && size_aligned)) {
			vkCmdFillBuffer(command_buffer->vk_command_buffer, buf_info->vk_buffer, c.offset, c.size, 0);
			if (unlikely(buf_info->is_host_visible)) {
				any_host_visible_dst = true;
			}
			continue;
		}
		// Vulkan VUID-vkCmdFillBuffer-dstOffset-00025 / size-00028 prohibit non-4B-aligned
		// offsets or sizes (other than VK_WHOLE_SIZE). Split into <=3B zero-staging copies
		// (vkCmdCopyBuffer has no 4B alignment restriction) plus a 4B-aligned vkCmdFillBuffer middle.
		uint64_t cur_off = c.offset;
		uint64_t rem = (c.size == VK_WHOLE_SIZE)
				? (cur_off < buf_info->size ? (buf_info->size - cur_off) : 0ull)
				: c.size;
		if (rem == 0ull) {
			continue;
		}
		if (unlikely(buf_info->is_host_visible)) {
			any_host_visible_dst = true;
		}
		if (zero_vk_buf == VK_NULL_HANDLE) {
			zero_vk_buf = _get_zero_staging_vk_buffer();
		}
		if ((cur_off & 3ull) != 0ull) {
			const uint64_t head = MIN(rem, 4ull - (cur_off & 3ull));
			if (likely(zero_vk_buf != VK_NULL_HANDLE)) {
				VkBufferCopy region = {};
				region.srcOffset = 0;
				region.dstOffset = cur_off;
				region.size = head;
				vkCmdCopyBuffer(command_buffer->vk_command_buffer, zero_vk_buf, buf_info->vk_buffer, 1, &region);
			} else {
				ERR_PRINT_ONCE("Vulkan zero staging buffer unavailable for unaligned clear head.");
			}
			cur_off += head;
			rem -= head;
		}
		if (rem >= 4ull) {
			const uint64_t aligned_mid = rem & ~3ull;
			vkCmdFillBuffer(command_buffer->vk_command_buffer, buf_info->vk_buffer, cur_off, aligned_mid, 0);
			cur_off += aligned_mid;
			rem -= aligned_mid;
		}
		if (rem > 0ull) {
			if (likely(zero_vk_buf != VK_NULL_HANDLE)) {
				VkBufferCopy region = {};
				region.srcOffset = 0;
				region.dstOffset = cur_off;
				region.size = rem;
				vkCmdCopyBuffer(command_buffer->vk_command_buffer, zero_vk_buf, buf_info->vk_buffer, 1, &region);
			} else {
				ERR_PRINT_ONCE("Vulkan zero staging buffer unavailable for unaligned clear tail.");
			}
		}
	}
	if (unlikely(any_host_visible_dst)) {
		command_buffer->needs_bda_host_read_barrier = true;
	}
	if (p_wrap_compute_barriers) {
		VkMemoryBarrier post = {};
		post.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		post.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 1, &post, 0, nullptr, 0, nullptr);
	}
}

static void _log_vulkan_bda_runtime_disabled_once() {
	static std::atomic<bool> s_logged_runtime_disable{ false };
	if (!s_logged_runtime_disable.load(std::memory_order_relaxed) &&
			!s_logged_runtime_disable.exchange(true, std::memory_order_relaxed)) {
		print_line("[VULKAN_BDA] runtime_disabled_by_env=1");
	}
}

static void _log_vulkan_bda_fallback(const char *p_op, const char *p_reason, uint32_t p_items, uint64_t p_total_bytes, uint32_t p_waves) {
	static std::atomic<uint32_t> s_fallback_log_count{ 0u };
	if (s_fallback_log_count.load(std::memory_order_relaxed) >= 8u) {
		return;
	}
	const uint32_t idx = s_fallback_log_count.fetch_add(1u, std::memory_order_relaxed);
	if (idx < 8u) {
		print_line(vformat("[VULKAN_BDA_FALLBACK] #%d op=%s reason=%s items=%d bytes=%d waves=%d",
				int64_t(idx + 1u), p_op, p_reason, int64_t(p_items), int64_t(p_total_bytes), int64_t(p_waves)));
	}
}

void RenderingDeviceDriverVulkan::command_clear_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchClear> p_clears) {
	if (p_clears.size() == 0) {
		return;
	}
	ERR_FAIL_COND(!p_clears.ptr());
	if (!bda_transfer_capable) {
		_command_clear_buffer_batch_transfer(p_cmd_buffer, p_clears, false);
		return;
	}
	const NativeDrainDiagnostic::EnvironmentValue env_disable_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *env_disable = env_disable_val.get();
	const bool bda_env_off = (env_disable != nullptr && env_disable[0] == '1');
	if (unlikely(bda_env_off)) {
		_log_vulkan_bda_runtime_disabled_once();
		_command_clear_buffer_batch_transfer(p_cmd_buffer, p_clears, true);
		return;
	}
	if (!_ensure_bda_transfer_pipelines_initialized()) {
		_command_clear_buffer_batch_transfer(p_cmd_buffer, p_clears, true);
		return;
	}

	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(command_buffer);

	// Collapse hundreds of per-buffer vkCmdFillBuffer calls (which stall Adreno/Mali 2D blitter
	// pipelines at ~15-25 us each) into 1-2 coalesced uvec4 BDA compute dispatches in COMPUTE_SHADER_BIT:
	// - Small clears (<= 1 KiB): 16-lane sub-warp uvec4 per 256 B chunk (4 chunks per 64-thread workgroup).
	// - Bulk clears (> 1 KiB): 64-lane warp uvec4 per 4 KiB chunk (4 unrolled uvec4 stores/lane, 100% warp occupancy).
	static constexpr uint64_t SMALL_CLEAR_MAX_BYTES = 1024ull;
	static constexpr uint64_t SMALL_CLEAR_CHUNK_BYTES = 256ull;
	static constexpr uint64_t BULK_CLEAR_CHUNK_BYTES = 4096ull;
	static constexpr uint32_t MAX_SMALL_CLEAR_DESCS = 131072u; // Up to 32 MiB per clear batch (~3 MiB scratch).
	static constexpr uint32_t MAX_BULK_CLEAR_DESCS = 16384u;
	static_assert(SMALL_CLEAR_CHUNK_BYTES == 256ull, "bda_scatter_copy sub-warp handles up to 256 B per chunk");

	thread_local LocalVector<BdaCopyDesc> tls_small_descs;
	thread_local LocalVector<BdaClearDesc> tls_bulk_descs;
	thread_local LocalVector<BufferBatchClear> tls_fallback;
	tls_small_descs.clear();
	tls_bulk_descs.clear();
	tls_fallback.clear();

	bool any_host_visible_dst = false;
	uint64_t total_clear_bytes = 0ull;
	uint64_t fallback_bytes = 0ull;
	const char *fallback_reason = nullptr;
	for (uint32_t i = 0; i < p_clears.size(); ++i) {
		const BufferBatchClear &c = p_clears[i];
		if (!c.buffer.id || c.size == 0u) {
			continue;
		}
		if (unlikely(c.size == VK_WHOLE_SIZE || c.size > UINT64_MAX - (BULK_CLEAR_CHUNK_BYTES - 1ull))) {
			if (fallback_reason == nullptr) {
				fallback_reason = "clear_whole_size";
			}
			tls_fallback.push_back(c);
			continue;
		}
		total_clear_bytes += c.size;
		const BufferInfo *buf_info = (const BufferInfo *)c.buffer.id;
		const uint64_t base_addr = buf_info->device_address;
		if (unlikely(base_addr == 0ull || ((base_addr | c.offset | c.size) & 3ull) != 0ull)) {
			if (fallback_reason == nullptr) {
				fallback_reason = (base_addr == 0ull) ? "clear_no_bda_addr" : "clear_unaligned";
			}
			fallback_bytes += c.size;
			tls_fallback.push_back(c);
			continue;
		}
		if (unlikely(buf_info->is_host_visible)) {
			any_host_visible_dst = true;
		}
		const uint64_t dst_addr = base_addr + c.offset;
		if (c.size <= SMALL_CLEAR_MAX_BYTES || bda_bulk_clear_pipeline == VK_NULL_HANDLE) {
			const uint64_t chunks64 = (c.size + SMALL_CLEAR_CHUNK_BYTES - 1ull) / SMALL_CLEAR_CHUNK_BYTES;
			if (unlikely(chunks64 > MAX_SMALL_CLEAR_DESCS || tls_small_descs.size() + uint32_t(chunks64) > MAX_SMALL_CLEAR_DESCS)) {
				if (fallback_reason == nullptr) {
					fallback_reason = "clear_max_small_descs";
				}
				fallback_bytes += c.size;
				tls_fallback.push_back(c);
				continue;
			}
			uint64_t rem = c.size;
			uint64_t cur = dst_addr;
			while (rem > 0ull) {
				const uint64_t step = MIN(rem, SMALL_CLEAR_CHUNK_BYTES);
				tls_small_descs.push_back({ 0ull, cur, uint32_t(step), 0u });
				cur += step;
				rem -= step;
			}
		} else {
			const uint64_t chunks64 = (c.size + BULK_CLEAR_CHUNK_BYTES - 1ull) / BULK_CLEAR_CHUNK_BYTES;
			if (unlikely(chunks64 > MAX_BULK_CLEAR_DESCS || tls_bulk_descs.size() + uint32_t(chunks64) > MAX_BULK_CLEAR_DESCS)) {
				if (fallback_reason == nullptr) {
					fallback_reason = "clear_max_bulk_descs";
				}
				fallback_bytes += c.size;
				tls_fallback.push_back(c);
				continue;
			}
			uint64_t rem = c.size;
			uint64_t cur = dst_addr;
			while (rem > 0ull) {
				const uint64_t step = MIN(rem, BULK_CLEAR_CHUNK_BYTES);
				tls_bulk_descs.push_back({ cur, uint32_t(step), 0u });
				cur += step;
				rem -= step;
			}
		}
	}

	const bool full_post_barrier = _bda_needs_full_post_barrier(physical_device_properties);
	bool dispatched_compute = false;
	if (!tls_small_descs.is_empty()) {
		const uint32_t bytes = tls_small_descs.size() * uint32_t(sizeof(BdaCopyDesc));
		uint64_t desc_addr = 0;
		if (likely(_bda_scratch_upload(command_buffer, tls_small_descs.ptr(), bytes, &desc_addr))) {
			BdaTransferPushConstants pc{ desc_addr, tls_small_descs.size(), 0u };
			vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, bda_scatter_copy_pipeline);
			vkCmdPushConstants(command_buffer->vk_command_buffer, bda_transfer_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
			vkCmdDispatch(command_buffer->vk_command_buffer, (tls_small_descs.size() + 3u) / 4u, 1u, 1u);
			if (unlikely(full_post_barrier)) {
				_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
			}
			dispatched_compute = true;
		} else {
			if (bda_scatter_copy_pipeline != VK_NULL_HANDLE && !bda_env_off) {
				_log_vulkan_bda_fallback("clear", "clear_scratch_upload_failed", p_clears.size(), total_clear_bytes, 0u);
			}
			_command_clear_buffer_batch_transfer(p_cmd_buffer, p_clears, true);
			return;
		}
	}

	if (!tls_bulk_descs.is_empty()) {
		const uint32_t bytes = tls_bulk_descs.size() * uint32_t(sizeof(BdaClearDesc));
		uint64_t desc_addr = 0;
		if (likely(_bda_scratch_upload(command_buffer, tls_bulk_descs.ptr(), bytes, &desc_addr))) {
			BdaTransferPushConstants pc{ desc_addr, tls_bulk_descs.size(), 0u };
			vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, bda_bulk_clear_pipeline);
			vkCmdPushConstants(command_buffer->vk_command_buffer, bda_transfer_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
			vkCmdDispatch(command_buffer->vk_command_buffer, tls_bulk_descs.size(), 1u, 1u);
			if (unlikely(full_post_barrier)) {
				_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
			}
			dispatched_compute = true;
		} else {
			if (dispatched_compute) {
				if (unlikely(any_host_visible_dst)) {
					command_buffer->needs_bda_host_read_barrier = true;
				}
				command_buffer->reset_compute_bind_cache();
			}
			if (bda_scatter_copy_pipeline != VK_NULL_HANDLE && !bda_env_off) {
				_log_vulkan_bda_fallback("clear", "clear_bulk_scratch_upload_failed", p_clears.size(), total_clear_bytes, 0u);
			}
			_command_clear_buffer_batch_transfer(p_cmd_buffer, p_clears, true);
			return;
		}
	}

	if (dispatched_compute) {
		if (unlikely(any_host_visible_dst)) {
			command_buffer->needs_bda_host_read_barrier = true;
		}
		command_buffer->reset_compute_bind_cache();
	}

	if (unlikely(!tls_fallback.is_empty())) {
		if (bda_scatter_copy_pipeline != VK_NULL_HANDLE && !bda_env_off) {
			_log_vulkan_bda_fallback("clear", fallback_reason ? fallback_reason : "clear_item_fallback", tls_fallback.size(), fallback_bytes, 0u);
		}
		_command_clear_buffer_batch_transfer(p_cmd_buffer, VectorView(tls_fallback.ptr(), tls_fallback.size()), true);
	}
}

void RenderingDeviceDriverVulkan::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) {
	ERR_FAIL_COND(p_regions.size() > 0 && !p_regions.ptr());
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *src_buf_info = (const BufferInfo *)p_src_buffer.id;
	const BufferInfo *dst_buf_info = (const BufferInfo *)p_dst_buffer.id;
	vkCmdCopyBuffer(command_buffer->vk_command_buffer, src_buf_info->vk_buffer, dst_buf_info->vk_buffer, p_regions.size(), (const VkBufferCopy *)p_regions.ptr());
}

void RenderingDeviceDriverVulkan::_command_copy_buffer_batch_transfer(CommandBufferID p_cmd_buffer, VectorView<BufferBatchCopy> p_copies, bool p_wrap_compute_barriers) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(command_buffer);

	bool any_valid = false;
	for (uint32_t i = 0; i < p_copies.size(); ++i) {
		if (p_copies[i].source.id && p_copies[i].destination.id && p_copies[i].region.size > 0u) {
			any_valid = true;
			break;
		}
	}
	if (!any_valid) {
		return;
	}

	if (p_wrap_compute_barriers) {
		VkMemoryBarrier pre = {};
		pre.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		pre.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 1, &pre, 0, nullptr, 0, nullptr);
	}

	// Coalesce consecutive copies sharing identical (source, destination) buffers into a
	// single multi-region vkCmdCopyBuffer call while strictly preserving copy order.
	bool any_host_visible_dst = false;
	thread_local LocalVector<VkBufferCopy> batched_regions;
	uint32_t i = 0;
	while (i < p_copies.size()) {
		const BufferBatchCopy &first = p_copies[i];
		if (!first.source.id || !first.destination.id || first.region.size == 0u) {
			++i;
			continue;
		}
		batched_regions.clear();
		uint32_t j = i;
		while (j < p_copies.size() && p_copies[j].source.id == first.source.id && p_copies[j].destination.id == first.destination.id) {
			if (p_copies[j].region.size > 0u) {
				VkBufferCopy region{};
				region.srcOffset = p_copies[j].region.src_offset;
				region.dstOffset = p_copies[j].region.dst_offset;
				region.size = p_copies[j].region.size;
				batched_regions.push_back(region);
			}
			++j;
		}
		if (!batched_regions.is_empty()) {
			const BufferInfo *src_buf_info = (const BufferInfo *)first.source.id;
			const BufferInfo *dst_buf_info = (const BufferInfo *)first.destination.id;
			vkCmdCopyBuffer(command_buffer->vk_command_buffer, src_buf_info->vk_buffer, dst_buf_info->vk_buffer, batched_regions.size(), batched_regions.ptr());
			if (unlikely(dst_buf_info->is_host_visible)) {
				any_host_visible_dst = true;
			}
		}
		i = j;
	}

	if (unlikely(any_host_visible_dst)) {
		command_buffer->needs_bda_host_read_barrier = true;
	}
	if (p_wrap_compute_barriers) {
		VkMemoryBarrier post = {};
		post.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		post.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 1, &post, 0, nullptr, 0, nullptr);
	}
}

void RenderingDeviceDriverVulkan::command_copy_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchCopy> p_copies) {
	if (p_copies.size() == 0) {
		return;
	}
	ERR_FAIL_COND(!p_copies.ptr());
	if (!bda_transfer_capable) {
		_command_copy_buffer_batch_transfer(p_cmd_buffer, p_copies, false);
		return;
	}
	const NativeDrainDiagnostic::EnvironmentValue env_disable_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *env_disable = env_disable_val.get();
	const bool bda_env_off = (env_disable != nullptr && env_disable[0] == '1');
	if (unlikely(bda_env_off)) {
		_log_vulkan_bda_runtime_disabled_once();
		_command_copy_buffer_batch_transfer(p_cmd_buffer, p_copies, true);
		return;
	}
	if (!_ensure_bda_transfer_pipelines_initialized()) {
		_command_copy_buffer_batch_transfer(p_cmd_buffer, p_copies, true);
		return;
	}

	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(command_buffer);

	// Collapse hundreds of scattered small vkCmdCopyBuffer calls (FrameParamRing uploads and
	// StatusRing gathers across distinct VkBuffers) into 1 BDA compute dispatch while preserving
	// exact sequential RAW/WAW/WAR hazard semantics across overlapping buffer accesses.
	struct WaveRange {
		uint32_t start = 0;
		uint32_t count = 0;
	};
	struct WriteTrackEntry {
		uint32_t epoch = 0u;
		uintptr_t buf_ptr = 0u;
		uint64_t max_end = 0u;
	};
	struct ReadTrackEntry {
		uint32_t epoch = 0u;
		uintptr_t buf_ptr = 0u;
	};
	static constexpr uint32_t TRACK_TABLE_SIZE = 8192u;
	static constexpr uint32_t TRACK_TABLE_MASK = TRACK_TABLE_SIZE - 1u;
	static constexpr uint32_t TRACK_MAX_PROBES = 64u;
	static constexpr uint32_t WAVE_TRACK_SPLIT_THRESHOLD = 4096u; // TRACK_TABLE_SIZE / 2u
	static constexpr uint64_t MAX_CHUNK_BYTES = 256ull;
	static constexpr uint64_t MAX_SINGLE_COPY_BYTES = 1024ull * 1024ull; // 1 MiB
	static constexpr uint32_t MAX_TOTAL_DESCS = 65536u;

	thread_local LocalVector<BdaCopyDesc> tls_descs;
	thread_local LocalVector<WaveRange> tls_waves;
	thread_local LocalVector<WriteTrackEntry> tls_write_track;
	thread_local LocalVector<ReadTrackEntry> tls_read_track;
	thread_local uint32_t tls_track_epoch = 0u;

	if (unlikely(tls_write_track.size() != TRACK_TABLE_SIZE)) {
		tls_write_track.resize(TRACK_TABLE_SIZE);
		tls_read_track.resize(TRACK_TABLE_SIZE);
	}

	tls_descs.clear();
	tls_waves.clear();

	auto bump_epoch = [&]() {
		if (++tls_track_epoch == 0u) {
			for (uint32_t i = 0; i < TRACK_TABLE_SIZE; ++i) {
				tls_write_track[i] = {};
				tls_read_track[i] = {};
			}
			tls_track_epoch = 1u;
		}
	};
	bump_epoch();

	auto hash_ptr = [](uintptr_t p) -> uint32_t {
		uint64_t x = uint64_t(p);
		x ^= x >> 33;
		x *= 0xff51afd7ed558ccdULL;
		x ^= x >> 33;
		return uint32_t(x) & TRACK_TABLE_MASK;
	};
	auto has_in_write_table = [&](uintptr_t p_buf, uint32_t p_hash, uint32_t p_ep) -> WriteTrackEntry * {
		uint32_t pos = p_hash;
		for (uint32_t probe = 0; probe < TRACK_MAX_PROBES; ++probe) {
			WriteTrackEntry &e = tls_write_track[pos];
			if (e.epoch != p_ep) {
				return nullptr;
			}
			if (e.buf_ptr == p_buf) {
				return &e;
			}
			pos = (pos + 1u) & TRACK_TABLE_MASK;
		}
		return nullptr;
	};
	auto has_in_read_table = [&](uintptr_t p_buf, uint32_t p_hash, uint32_t p_ep) -> bool {
		uint32_t pos = p_hash;
		for (uint32_t probe = 0; probe < TRACK_MAX_PROBES; ++probe) {
			const ReadTrackEntry &e = tls_read_track[pos];
			if (e.epoch != p_ep) {
				return false;
			}
			if (e.buf_ptr == p_buf) {
				return true;
			}
			pos = (pos + 1u) & TRACK_TABLE_MASK;
		}
		return false;
	};
	auto insert_read_table = [&](uintptr_t p_buf, uint32_t p_hash, uint32_t p_ep, uint32_t &r_count) -> bool {
		uint32_t pos = p_hash;
		for (uint32_t probe = 0; probe < TRACK_MAX_PROBES; ++probe) {
			ReadTrackEntry &e = tls_read_track[pos];
			if (e.epoch != p_ep) {
				e.epoch = p_ep;
				e.buf_ptr = p_buf;
				++r_count;
				return true;
			}
			if (e.buf_ptr == p_buf) {
				return true;
			}
			pos = (pos + 1u) & TRACK_TABLE_MASK;
		}
		return false;
	};
	auto insert_write_table = [&](uintptr_t p_buf, uint32_t p_hash, uint64_t p_end, uint32_t p_ep, uint32_t &r_count) -> WriteTrackEntry * {
		uint32_t pos = p_hash;
		for (uint32_t probe = 0; probe < TRACK_MAX_PROBES; ++probe) {
			WriteTrackEntry &e = tls_write_track[pos];
			if (e.epoch != p_ep) {
				e.epoch = p_ep;
				e.buf_ptr = p_buf;
				e.max_end = p_end;
				++r_count;
				return &e;
			}
			if (e.buf_ptr == p_buf) {
				e.max_end = p_end;
				return &e;
			}
			pos = (pos + 1u) & TRACK_TABLE_MASK;
		}
		return nullptr;
	};

	const uint32_t count = p_copies.size();
	auto compute_total_copy_bytes = [&]() -> uint64_t {
		uint64_t sum = 0ull;
		for (uint32_t k = 0u; k < count; ++k) {
			if (p_copies[k].source.id && p_copies[k].destination.id) {
				sum += p_copies[k].region.size;
			}
		}
		return sum;
	};
	bool can_scatter = true;
	bool any_host_visible_dst = false;
	const char *fallback_reason = nullptr;
	const char *wave_split_reason = nullptr;
	uint32_t wave_start = 0u;
	uint32_t wave_write_entries = 0u;
	uint32_t wave_read_entries = 0u;
	uintptr_t last_src_key = 0u;
	uintptr_t last_dst_key = 0u;
	WriteTrackEntry *last_dst_we = nullptr;
	tls_descs.reserve(count);

	for (uint32_t i = 0; i < count; ++i) {
		const BufferBatchCopy &c = p_copies[i];
		if (unlikely(!c.source.id || !c.destination.id || c.region.size == 0u)) {
			continue;
		}
		const uint64_t copy_size = c.region.size;
		const BufferInfo *src = (const BufferInfo *)c.source.id;
		const BufferInfo *dst = (const BufferInfo *)c.destination.id;
		const uint64_t src_base = src->device_address;
		const uint64_t dst_base = dst->device_address;
		if (unlikely(src->vk_buffer == dst->vk_buffer ||
					src_base == 0ull || dst_base == 0ull ||
					copy_size > MAX_SINGLE_COPY_BYTES ||
					((src_base | dst_base | c.region.src_offset | c.region.dst_offset | copy_size) & 3ull) != 0ull)) {
			if (src->vk_buffer == dst->vk_buffer) {
				fallback_reason = "copy_same_buffer";
			} else if (src_base == 0ull || dst_base == 0ull) {
				fallback_reason = "copy_no_bda_addr";
			} else if (copy_size > MAX_SINGLE_COPY_BYTES) {
				fallback_reason = "copy_exceeds_max_single_bytes";
			} else {
				fallback_reason = "copy_unaligned";
			}
			can_scatter = false;
			break;
		}
		if (dst->is_host_visible) {
			any_host_visible_dst = true;
		}
		const uint32_t chunks = uint32_t((copy_size + MAX_CHUNK_BYTES - 1ull) / MAX_CHUNK_BYTES);
		if (unlikely(tls_descs.size() + chunks > MAX_TOTAL_DESCS)) {
			fallback_reason = "copy_exceeds_max_total_descs";
			can_scatter = false;
			break;
		}

		const uintptr_t src_key = uintptr_t(src);
		const uintptr_t dst_key = uintptr_t(dst);
		const uint64_t dst_end = c.region.dst_offset + copy_size;
		uint32_t ep = tls_track_epoch;
		bool need_barrier = false;
		const char *barrier_reason = nullptr;
		bool src_already_in_read = false;
		bool dst_already_updated = false;
		uint32_t src_hash = 0u;
		uint32_t dst_hash = 0u;
		bool have_src_hash = false;
		bool have_dst_hash = false;

		if (unlikely(wave_write_entries >= WAVE_TRACK_SPLIT_THRESHOLD || wave_read_entries >= WAVE_TRACK_SPLIT_THRESHOLD)) {
			need_barrier = true;
			barrier_reason = "multi_wave_track_table_half_full";
		} else {
			if (likely(src_key == last_src_key)) {
				src_already_in_read = true;
			} else {
				src_hash = hash_ptr(src_key);
				have_src_hash = true;
				if (unlikely(has_in_write_table(src_key, src_hash, ep) != nullptr)) {
					need_barrier = true;
					barrier_reason = "multi_wave_raw_hazard";
				}
			}
			if (likely(!need_barrier)) {
				if (likely(dst_key == last_dst_key && last_dst_we != nullptr)) {
					if (unlikely(c.region.dst_offset < last_dst_we->max_end)) {
						need_barrier = true;
						barrier_reason = "multi_wave_dst_order_or_waw";
					} else {
						last_dst_we->max_end = dst_end;
						dst_already_updated = true;
					}
				} else {
					dst_hash = hash_ptr(dst_key);
					have_dst_hash = true;
					if (unlikely(has_in_read_table(dst_key, dst_hash, ep))) {
						need_barrier = true;
						barrier_reason = "multi_wave_war_hazard";
					} else if (WriteTrackEntry *we = has_in_write_table(dst_key, dst_hash, ep)) {
						if (unlikely(c.region.dst_offset < we->max_end)) {
							need_barrier = true;
							barrier_reason = "multi_wave_dst_order_or_waw";
						} else {
							we->max_end = dst_end;
							last_dst_key = dst_key;
							last_dst_we = we;
							dst_already_updated = true;
						}
					}
				}
			}
		}

		if (unlikely(need_barrier && tls_descs.size() > wave_start)) {
			if (wave_split_reason == nullptr) {
				wave_split_reason = barrier_reason;
			}
			tls_waves.push_back({ wave_start, tls_descs.size() - wave_start });
			wave_start = tls_descs.size();
			wave_write_entries = 0u;
			wave_read_entries = 0u;
			bump_epoch();
			ep = tls_track_epoch;
			last_src_key = 0u;
			last_dst_key = 0u;
			last_dst_we = nullptr;
			src_already_in_read = false;
			dst_already_updated = false;
		}

		if (!src_already_in_read) {
			if (!have_src_hash) {
				src_hash = hash_ptr(src_key);
				have_src_hash = true;
			}
			if (unlikely(!insert_read_table(src_key, src_hash, ep, wave_read_entries))) {
				fallback_reason = "copy_read_table_probe_overflow";
				can_scatter = false;
				break;
			}
			last_src_key = src_key;
		}
		if (!dst_already_updated) {
			if (!have_dst_hash) {
				dst_hash = hash_ptr(dst_key);
				have_dst_hash = true;
			}
			WriteTrackEntry *we = insert_write_table(dst_key, dst_hash, dst_end, ep, wave_write_entries);
			if (unlikely(we == nullptr)) {
				fallback_reason = "copy_write_table_probe_overflow";
				can_scatter = false;
				break;
			}
			last_dst_key = dst_key;
			last_dst_we = we;
		}

		static_assert(MAX_CHUNK_BYTES == 256ull, "bda_scatter_copy sub-warp handles up to 256 B per chunk");
		uint64_t rem = copy_size;
		uint64_t s_cur = src_base + c.region.src_offset;
		uint64_t d_cur = dst_base + c.region.dst_offset;
		while (rem > 0ull) {
			const uint64_t step = MIN(rem, MAX_CHUNK_BYTES);
			tls_descs.push_back({ s_cur, d_cur, uint32_t(step), 0u });
			s_cur += step;
			d_cur += step;
			rem -= step;
		}
	}

	if (likely(can_scatter)) {
		if (tls_descs.is_empty()) {
			return;
		}
		if (tls_descs.size() > wave_start) {
			tls_waves.push_back({ wave_start, tls_descs.size() - wave_start });
		}
		const uint32_t desc_bytes = tls_descs.size() * uint32_t(sizeof(BdaCopyDesc));
		uint64_t desc_base_addr = 0;
		if (likely(_bda_scratch_upload(command_buffer, tls_descs.ptr(), desc_bytes, &desc_base_addr))) {
			if (unlikely(tls_waves.size() > 1u && bda_scatter_copy_pipeline != VK_NULL_HANDLE && !bda_env_off)) {
				_log_vulkan_bda_fallback(
						"copy",
						wave_split_reason ? wave_split_reason : "multi_wave_split",
						count,
						compute_total_copy_bytes(),
						tls_waves.size());
			}
			vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, bda_scatter_copy_pipeline);
			const bool full_post_barrier = _bda_needs_full_post_barrier(physical_device_properties);
			for (uint32_t w = 0; w < tls_waves.size(); ++w) {
				if (unlikely(w > 0u)) {
					if (unlikely(full_post_barrier)) {
						_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
					} else {
						VkMemoryBarrier mb = {};
						mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
						mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
						mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
						vkCmdPipelineBarrier(
								command_buffer->vk_command_buffer,
								VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
								VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
								0, 1, &mb, 0, nullptr, 0, nullptr);
					}
				}
				const WaveRange &wr = tls_waves[w];
				BdaTransferPushConstants pc{
					desc_base_addr + uint64_t(wr.start) * uint64_t(sizeof(BdaCopyDesc)),
					wr.count,
					0u
				};
				vkCmdPushConstants(command_buffer->vk_command_buffer, bda_transfer_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
				vkCmdDispatch(command_buffer->vk_command_buffer, (wr.count + 3u) / 4u, 1u, 1u);
			}
			if (unlikely(full_post_barrier)) {
				_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
			}
			// Vulkan spec 7.9: defer SHADER_WRITE -> HOST_READ barrier until command_buffer_end so
			// mid-frame waves do not stall behind an Adreno UCHE L2 flush.
			if (any_host_visible_dst) {
				command_buffer->needs_bda_host_read_barrier = true;
			}
			command_buffer->reset_compute_bind_cache();
			return;
		}
		fallback_reason = "copy_scratch_upload_failed";
	}

	if (bda_scatter_copy_pipeline != VK_NULL_HANDLE && !bda_env_off) {
		_log_vulkan_bda_fallback(
				"copy",
				fallback_reason ? fallback_reason : "copy_fallback",
				count,
				compute_total_copy_bytes(),
				tls_waves.size());
	}
	_command_copy_buffer_batch_transfer(p_cmd_buffer, p_copies, true);
}

bool RenderingDeviceDriverVulkan::supports_particles_external_guard_fused_batch() const {
	if (!bda_transfer_capable) {
		return false;
	}
	const NativeDrainDiagnostic::EnvironmentValue env_disable_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *env_disable = env_disable_val.get();
	if (unlikely(env_disable != nullptr && env_disable[0] == '1')) {
		_log_vulkan_bda_runtime_disabled_once();
		return false;
	}
	if (!const_cast<RenderingDeviceDriverVulkan *>(this)->_ensure_bda_transfer_pipelines_initialized()) {
		return false;
	}
	return bda_particles_external_guard_fused_pipeline != VK_NULL_HANDLE && bda_transfer_pipeline_layout != VK_NULL_HANDLE;
}

void RenderingDeviceDriverVulkan::command_particles_external_guard_fused_batch(CommandBufferID p_cmd_buffer, VectorView<ParticlesExternalGuardFusedDesc> p_descs, bool p_any_host_visible_dst) {
	if (unlikely(p_descs.size() == 0u)) {
		return;
	}
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	ERR_FAIL_NULL(command_buffer);
	const uint32_t desc_count = p_descs.size();
	auto zero_indirect_command_buffers = [&]() {
		// Defense-in-depth on OOM / scratch cap exhaustion or runtime BDA disable: zero each
		// item's indirect commands buffer via vkCmdFillBuffer so stale Frame N-1 indirect draw
		// arguments never execute.
		struct FallbackZeroTarget {
			VkBuffer vk_buffer = VK_NULL_HANDLE;
			uint64_t size_bytes = 0;
			bool is_host_visible = false;
		};
		thread_local LocalVector<FallbackZeroTarget> tls_zero_targets;
		tls_zero_targets.clear();
		{
			MutexLock lock(bda_address_map_mutex);
			for (uint32_t i = 0; i < desc_count; ++i) {
				const ParticlesExternalGuardFusedDesc &d = p_descs[i];
				if (d.commands_addr == 0ull || d.commands_words == 0u) {
					continue;
				}
				const BufferInfo *const *found = bda_buffers_by_address.getptr(d.commands_addr);
				if (found && *found) {
					const BufferInfo *cmd_buf = *found;
					const uint64_t fill_bytes = MIN(uint64_t(d.commands_words) * 4ull, cmd_buf->size) & ~3ull;
					if (fill_bytes > 0ull) {
						bool merged = false;
						for (uint32_t j = 0; j < tls_zero_targets.size(); ++j) {
							if (tls_zero_targets[j].vk_buffer == cmd_buf->vk_buffer) {
								tls_zero_targets[j].size_bytes = MAX(tls_zero_targets[j].size_bytes, fill_bytes);
								tls_zero_targets[j].is_host_visible = tls_zero_targets[j].is_host_visible || cmd_buf->is_host_visible;
								merged = true;
								break;
							}
						}
						if (!merged) {
							tls_zero_targets.push_back({ cmd_buf->vk_buffer, fill_bytes, cmd_buf->is_host_visible });
						}
					}
				}
			}
		}
		if (!tls_zero_targets.is_empty()) {
			VkMemoryBarrier pre = {};
			pre.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
			pre.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(
					command_buffer->vk_command_buffer,
					VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT,
					0, 1, &pre, 0, nullptr, 0, nullptr);
			bool any_hv = p_any_host_visible_dst;
			for (uint32_t i = 0; i < tls_zero_targets.size(); ++i) {
				vkCmdFillBuffer(command_buffer->vk_command_buffer, tls_zero_targets[i].vk_buffer, 0, tls_zero_targets[i].size_bytes, 0);
				if (tls_zero_targets[i].is_host_visible) {
					any_hv = true;
				}
			}
			VkMemoryBarrier post = {};
			post.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
			post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			post.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			vkCmdPipelineBarrier(
					command_buffer->vk_command_buffer,
					VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
					0, 1, &post, 0, nullptr, 0, nullptr);
			if (unlikely(any_hv)) {
				command_buffer->needs_bda_host_read_barrier = true;
			}
		}
	};
	const NativeDrainDiagnostic::EnvironmentValue env_disable_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *env_disable = env_disable_val.get();
	if (unlikely(env_disable != nullptr && env_disable[0] == '1')) {
		_log_vulkan_bda_runtime_disabled_once();
		zero_indirect_command_buffers();
		return;
	}
	if (unlikely(!bda_transfer_capable || !_ensure_bda_transfer_pipelines_initialized() ||
				bda_particles_external_guard_fused_pipeline == VK_NULL_HANDLE ||
				bda_transfer_pipeline_layout == VK_NULL_HANDLE)) {
		ERR_FAIL_MSG("Vulkan BDA particles external guard fused batch pipeline is unavailable.");
	}
	const uint32_t desc_bytes = desc_count * uint32_t(sizeof(ParticlesExternalGuardFusedDesc));
	uint64_t desc_addr = 0;
	if (unlikely(!_bda_scratch_upload(command_buffer, p_descs.ptr(), desc_bytes, &desc_addr))) {
		zero_indirect_command_buffers();
		ERR_FAIL_MSG("Vulkan BDA scratch upload failed for particles external guard fused batch; zeroed indirect command buffers.");
	}
	BdaTransferPushConstants pc{ desc_addr, desc_count, 0u };
	vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, bda_particles_external_guard_fused_pipeline);
	vkCmdPushConstants(command_buffer->vk_command_buffer, bda_transfer_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
	vkCmdDispatch(command_buffer->vk_command_buffer, (desc_count + 63u) / 64u, 1u, 1u);
	if (unlikely(_bda_needs_full_post_barrier(physical_device_properties))) {
		_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
	}
	if (unlikely(p_any_host_visible_dst)) {
		command_buffer->needs_bda_host_read_barrier = true;
	}
	command_buffer->reset_compute_bind_cache();
}

bool RenderingDeviceDriverVulkan::command_wave_status_gather(
		CommandBufferID p_cmd_buffer,
		BufferID p_dst_status_buffer,
		uint64_t p_dst_slot_byte_offset,
		uint64_t p_wave_exec_seq,
		uint32_t p_fault_count,
		uint32_t p_gate_count,
		uint32_t p_count_count,
		VectorView<WaveStatusGatherDesc> p_gathers,
		WaveCompletionCallback p_completion_callback,
		void *p_completion_userdata) {
	(void)p_fault_count;
	(void)p_gate_count;
	(void)p_count_count;
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!command_buffer) {
		return false;
	}
	if (p_dst_status_buffer.id != 0 && p_gathers.size() > 0) {
		thread_local LocalVector<BufferBatchCopy> copies;
		copies.clear();
		copies.reserve(p_gathers.size());
		for (uint32_t i = 0; i < p_gathers.size(); ++i) {
			const WaveStatusGatherDesc &g = p_gathers[i];
			if (!g.source.id || g.byte_size == 0u) {
				continue;
			}
			BufferBatchCopy c;
			c.source = g.source;
			c.destination = p_dst_status_buffer;
			c.region.src_offset = g.src_byte_offset;
			c.region.dst_offset = p_dst_slot_byte_offset + uint64_t(g.dst_byte_offset);
			c.region.size = uint64_t(g.byte_size);
			copies.push_back(c);
		}
		if (!copies.is_empty()) {
			command_copy_buffer_batch(p_cmd_buffer, VectorView<BufferBatchCopy>(copies.ptr(), copies.size()));
		}
	}
	if (p_completion_callback != nullptr) {
		PendingWaveCompletion pending;
		pending.cb = p_completion_callback;
		pending.userdata = p_completion_userdata;
		pending.exec_seq = p_wave_exec_seq;
		command_buffer->pending_wave_completions.push_back(pending);
		return true;
	}
	return false;
}

bool RenderingDeviceDriverVulkan::command_wave_status_gather_batch(
		CommandBufferID p_cmd_buffer,
		VectorView<WaveStatusGatherBatchItem> p_items,
		VectorView<WaveStatusGatherDesc> p_all_gathers) {
	const uint32_t item_count = p_items.size();
	if (item_count == 0u) {
		return true;
	}
	if (!bda_transfer_capable) {
		return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
	}
	const NativeDrainDiagnostic::EnvironmentValue env_disable_batch_val("ANGE_VFX_DISABLE_VULKAN_BATCH_STATUS_GATHER");
	const char *env_disable_batch = env_disable_batch_val.get();
	if (unlikely(env_disable_batch != nullptr && env_disable_batch[0] == '1')) {
		return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
	}
	const NativeDrainDiagnostic::EnvironmentValue env_disable_bda_val("ANGE_VFX_DISABLE_VULKAN_BDA");
	const char *env_disable_bda = env_disable_bda_val.get();
	if (unlikely(env_disable_bda != nullptr && env_disable_bda[0] == '1')) {
		_log_vulkan_bda_runtime_disabled_once();
		return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
	}
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!command_buffer) {
		return false;
	}
	if (!_ensure_bda_transfer_pipelines_initialized() ||
			bda_wave_status_gather_batch_pipeline == VK_NULL_HANDLE ||
			bda_transfer_pipeline_layout == VK_NULL_HANDLE) {
		return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
	}

	static constexpr uint32_t MAX_STATUS_WORD_DESCS = 131072u; // 2 MiB scratch / 512 KiB gathered status words per batch.
	struct DstWriteRange {
		uint64_t dst_id = 0;
		uint64_t start = 0;
		uint64_t end = 0;
	};
	thread_local LocalVector<BdaStatusWordCopyDesc> tls_word_descs;
	thread_local LocalVector<BufferBatchCopy> tls_fallback_copies;
	thread_local LocalVector<uint64_t> tls_dst_ids;
	thread_local LocalVector<DstWriteRange> tls_dst_ranges;
	tls_word_descs.clear();
	tls_fallback_copies.clear();
	tls_dst_ids.clear();
	tls_dst_ranges.clear();

	bool any_shared_dst_buf = false;
	tls_dst_ids.reserve(item_count);
	for (uint32_t wi = 0u; wi < item_count; ++wi) {
		const uint64_t dst_id = p_items[wi].dst_status_buffer.id;
		if (dst_id == 0u) {
			continue;
		}
		bool seen = false;
		for (uint32_t k = 0u; k < tls_dst_ids.size(); ++k) {
			if (tls_dst_ids[k] == dst_id) {
				seen = true;
				any_shared_dst_buf = true;
				break;
			}
		}
		if (!seen) {
			tls_dst_ids.push_back(dst_id);
		}
	}

	bool any_host_visible_dst = false;
	bool need_sequential_fallback = false;
	for (uint32_t wi = 0u; wi < item_count && !need_sequential_fallback; ++wi) {
		const WaveStatusGatherBatchItem &item = p_items[wi];
		if (item.dst_status_buffer.id == 0u || item.desc_count == 0u ||
				item.desc_offset > p_all_gathers.size() || item.desc_count > p_all_gathers.size() - item.desc_offset) {
			continue;
		}
		const BufferInfo *dst_info = (const BufferInfo *)item.dst_status_buffer.id;
		const uint64_t dst_base = dst_info ? dst_info->device_address : 0ull;
		for (uint32_t di = 0u; di < item.desc_count; ++di) {
			const WaveStatusGatherDesc &g = p_all_gathers[item.desc_offset + di];
			if (!g.source.id || g.byte_size == 0u) {
				continue;
			}
			for (uint32_t k = 0u; k < tls_dst_ids.size(); ++k) {
				if (tls_dst_ids[k] == g.source.id) {
					need_sequential_fallback = true;
					break;
				}
			}
			if (unlikely(need_sequential_fallback)) {
				break;
			}
			const uint64_t dst_off = item.dst_slot_byte_offset + uint64_t(g.dst_byte_offset);
			const uint64_t copy_bytes = uint64_t(g.byte_size);
			if (unlikely(any_shared_dst_buf || item.desc_count > 1u)) {
				const uint64_t dst_end = dst_off + copy_bytes;
				for (uint32_t r = 0u; r < tls_dst_ranges.size(); ++r) {
					const DstWriteRange &prev = tls_dst_ranges[r];
					if (prev.dst_id == item.dst_status_buffer.id &&
							dst_off < prev.end && prev.start < dst_end) {
						need_sequential_fallback = true;
						break;
					}
				}
				if (unlikely(need_sequential_fallback)) {
					break;
				}
				tls_dst_ranges.push_back({ item.dst_status_buffer.id, dst_off, dst_end });
			}

			const BufferInfo *src_info = (const BufferInfo *)g.source.id;
			const uint64_t src_base = src_info ? src_info->device_address : 0ull;
			if (unlikely(src_base == 0ull || dst_base == 0ull ||
						((src_base | g.src_byte_offset | dst_base | dst_off | copy_bytes) & 3ull) != 0ull)) {
				BufferBatchCopy c;
				c.source = g.source;
				c.destination = item.dst_status_buffer;
				c.region.src_offset = g.src_byte_offset;
				c.region.dst_offset = dst_off;
				c.region.size = copy_bytes;
				tls_fallback_copies.push_back(c);
				continue;
			}

			const uint32_t words = uint32_t(copy_bytes >> 2u);
			if (unlikely(words > MAX_STATUS_WORD_DESCS || tls_word_descs.size() > MAX_STATUS_WORD_DESCS - words)) {
				need_sequential_fallback = true;
				break;
			}
			if (unlikely(dst_info->is_host_visible)) {
				any_host_visible_dst = true;
			}
			const uint64_t s_addr = src_base + g.src_byte_offset;
			const uint64_t d_addr = dst_base + dst_off;
			const uint32_t base_idx = tls_word_descs.size();
			tls_word_descs.resize_uninitialized(base_idx + words);
			BdaStatusWordCopyDesc *out = tls_word_descs.ptr() + base_idx;
			for (uint32_t w = 0u; w < words; ++w) {
				const uint64_t byte_off = uint64_t(w) << 2u;
				out[w].src_addr = s_addr + byte_off;
				out[w].dst_addr = d_addr + byte_off;
			}
		}
	}

	if (unlikely(need_sequential_fallback)) {
		return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
	}

	if (!tls_word_descs.is_empty()) {
		const uint32_t word_count = tls_word_descs.size();
		const uint32_t desc_bytes = word_count * uint32_t(sizeof(BdaStatusWordCopyDesc));
		uint64_t desc_addr = 0;
		if (unlikely(!_bda_scratch_upload(command_buffer, tls_word_descs.ptr(), desc_bytes, &desc_addr))) {
			_log_vulkan_bda_fallback("status_gather_batch", "scratch_upload_failed", item_count, uint64_t(word_count) * 4ull, 1u);
			return RenderingDeviceDriver::command_wave_status_gather_batch(p_cmd_buffer, p_items, p_all_gathers);
		}
		BdaTransferPushConstants pc{ desc_addr, word_count, 0u };
		vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, bda_wave_status_gather_batch_pipeline);
		vkCmdPushConstants(command_buffer->vk_command_buffer, bda_transfer_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
		vkCmdDispatch(command_buffer->vk_command_buffer, (word_count + 63u) / 64u, 1u, 1u);
		if (unlikely(_bda_needs_full_post_barrier(physical_device_properties))) {
			_emit_bda_full_post_barrier(command_buffer->vk_command_buffer);
		}
		// Vulkan spec 7.9: defer SHADER_WRITE -> HOST_READ barrier until command_buffer_end so
		// mid-frame waves do not stall behind an Adreno UCHE L2 flush.
		if (any_host_visible_dst) {
			command_buffer->needs_bda_host_read_barrier = true;
		}
		command_buffer->reset_compute_bind_cache();
	}

	if (unlikely(!tls_fallback_copies.is_empty())) {
		_command_copy_buffer_batch_transfer(p_cmd_buffer, VectorView<BufferBatchCopy>(tls_fallback_copies.ptr(), tls_fallback_copies.size()), true);
	}

	for (uint32_t wi = 0u; wi < item_count; ++wi) {
		const WaveStatusGatherBatchItem &item = p_items[wi];
		if (item.completion_callback != nullptr) {
			PendingWaveCompletion pending;
			pending.cb = item.completion_callback;
			pending.userdata = item.completion_userdata;
			pending.exec_seq = item.wave_exec_seq;
			command_buffer->pending_wave_completions.push_back(pending);
		}
	}
	return true;
}

void RenderingDeviceDriverVulkan::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	ERR_FAIL_COND(p_regions.size() > 0 && !p_regions.ptr());
	ERR_FAIL_INDEX(p_src_texture_layout, TEXTURE_LAYOUT_MAX);
	ERR_FAIL_INDEX(p_dst_texture_layout, TEXTURE_LAYOUT_MAX);

	VkImageCopy *vk_copy_regions = ALLOCA_ARRAY(VkImageCopy, p_regions.size());
	for (uint32_t i = 0; i < p_regions.size(); i++) {
		_texture_copy_region_to_vk(p_regions[i], &vk_copy_regions[i]);
	}

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const TextureInfo *src_tex_info = (const TextureInfo *)p_src_texture.id;
	const TextureInfo *dst_tex_info = (const TextureInfo *)p_dst_texture.id;

#ifdef DEBUG_ENABLED
	if (src_tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_src_texture must not be used in command_copy_texture.");
	}
	if (dst_tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_dst_texture must not be used in command_copy_texture.");
	}
#endif

	vkCmdCopyImage(command_buffer->vk_command_buffer, src_tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_src_texture_layout], dst_tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_dst_texture_layout], p_regions.size(), vk_copy_regions);
}

void RenderingDeviceDriverVulkan::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	ERR_FAIL_INDEX(p_src_texture_layout, TEXTURE_LAYOUT_MAX);
	ERR_FAIL_INDEX(p_dst_texture_layout, TEXTURE_LAYOUT_MAX);

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const TextureInfo *src_tex_info = (const TextureInfo *)p_src_texture.id;
	const TextureInfo *dst_tex_info = (const TextureInfo *)p_dst_texture.id;

	VkImageResolve vk_resolve = {};
	vk_resolve.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vk_resolve.srcSubresource.mipLevel = p_src_mipmap;
	vk_resolve.srcSubresource.baseArrayLayer = p_src_layer;
	vk_resolve.srcSubresource.layerCount = 1;
	vk_resolve.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vk_resolve.dstSubresource.mipLevel = p_dst_mipmap;
	vk_resolve.dstSubresource.baseArrayLayer = p_dst_layer;
	vk_resolve.dstSubresource.layerCount = 1;
	vk_resolve.extent.width = MAX(1u, src_tex_info->vk_create_info.extent.width >> p_src_mipmap);
	vk_resolve.extent.height = MAX(1u, src_tex_info->vk_create_info.extent.height >> p_src_mipmap);
	vk_resolve.extent.depth = MAX(1u, src_tex_info->vk_create_info.extent.depth >> p_src_mipmap);

#ifdef DEBUG_ENABLED
	if (src_tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_src_texture must not be used in command_resolve_texture. Use a resolve store action pass instead.");
	}
	if (dst_tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_dst_texture must not be used in command_resolve_texture.");
	}
#endif

	vkCmdResolveImage(command_buffer->vk_command_buffer, src_tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_src_texture_layout], dst_tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_dst_texture_layout], 1, &vk_resolve);
}

void RenderingDeviceDriverVulkan::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	ERR_FAIL_INDEX(p_texture_layout, TEXTURE_LAYOUT_MAX);

	VkClearColorValue vk_color = {};
	memcpy(&vk_color.float32, p_color.components, sizeof(VkClearColorValue::float32));

	VkImageSubresourceRange vk_subresources = {};
	_texture_subresource_range_to_vk(p_subresources, &vk_subresources);

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
#ifdef DEBUG_ENABLED
	if (tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_texture must not be used in command_clear_color_texture. Use a clear store action pass instead.");
	}
#endif
	vkCmdClearColorImage(command_buffer->vk_command_buffer, tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_texture_layout], &vk_color, 1, &vk_subresources);
}

void RenderingDeviceDriverVulkan::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	ERR_FAIL_INDEX(p_texture_layout, TEXTURE_LAYOUT_MAX);

	VkClearDepthStencilValue vk_depth_stencil = {};
	vk_depth_stencil.depth = p_depth;
	vk_depth_stencil.stencil = p_stencil;

	VkImageSubresourceRange vk_subresources = {};
	_texture_subresource_range_to_vk(p_subresources, &vk_subresources);

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
#ifdef DEBUG_ENABLED
	if (tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_texture must not be used in command_clear_depth_stencil_texture. Use a clear store action pass instead.");
	}
#endif
	vkCmdClearDepthStencilImage(command_buffer->vk_command_buffer, tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_texture_layout], &vk_depth_stencil, 1, &vk_subresources);
}

void RenderingDeviceDriverVulkan::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	ERR_FAIL_COND(p_regions.size() > 0 && !p_regions.ptr());
	ERR_FAIL_INDEX(p_dst_texture_layout, TEXTURE_LAYOUT_MAX);

	const TextureInfo *tex_info = (const TextureInfo *)p_dst_texture.id;

	if (tex_info->is_subsampled) {
		// Subsampled images can't be copied into, only used as attachments to a framebuffer.
		return;
	}

	uint32_t pixel_size = get_image_format_pixel_size(tex_info->rd_format);
	uint32_t block_size = get_compressed_image_format_block_byte_size(tex_info->rd_format);
	uint32_t block_w, block_h;
	get_compressed_image_format_block_dimensions(tex_info->rd_format, block_w, block_h);

	VkBufferImageCopy *vk_copy_regions = ALLOCA_ARRAY(VkBufferImageCopy, p_regions.size());
	for (uint32_t i = 0; i < p_regions.size(); i++) {
		_buffer_texture_copy_region_to_vk(p_regions[i], p_regions[i].row_pitch * block_w / (pixel_size * block_size), &vk_copy_regions[i]);
	}

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_src_buffer.id;
#ifdef DEBUG_ENABLED
	if (tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_dst_texture must not be used in command_copy_buffer_to_texture.");
	}
#endif
	vkCmdCopyBufferToImage(command_buffer->vk_command_buffer, buf_info->vk_buffer, tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_dst_texture_layout], p_regions.size(), vk_copy_regions);
}

void RenderingDeviceDriverVulkan::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	ERR_FAIL_COND(p_regions.size() > 0 && !p_regions.ptr());
	ERR_FAIL_INDEX(p_src_texture_layout, TEXTURE_LAYOUT_MAX);

	const TextureInfo *tex_info = (const TextureInfo *)p_src_texture.id;

	uint32_t pixel_size = get_image_format_pixel_size(tex_info->rd_format);
	uint32_t block_size = get_compressed_image_format_block_byte_size(tex_info->rd_format);
	uint32_t block_w, block_h;
	get_compressed_image_format_block_dimensions(tex_info->rd_format, block_w, block_h);

	VkBufferImageCopy *vk_copy_regions = ALLOCA_ARRAY(VkBufferImageCopy, p_regions.size());
	for (uint32_t i = 0; i < p_regions.size(); i++) {
		_buffer_texture_copy_region_to_vk(p_regions[i], p_regions[i].row_pitch * block_w / (pixel_size * block_size), &vk_copy_regions[i]);
	}

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_dst_buffer.id;
#ifdef DEBUG_ENABLED
	if (tex_info->transient) {
		ERR_PRINT("TEXTURE_USAGE_TRANSIENT_BIT p_src_texture must not be used in command_copy_texture_to_buffer.");
	}
#endif
	vkCmdCopyImageToBuffer(command_buffer->vk_command_buffer, tex_info->vk_view_create_info.image, RD_TO_VK_LAYOUT[p_src_texture_layout], buf_info->vk_buffer, p_regions.size(), vk_copy_regions);
}

/******************/
/**** PIPELINE ****/
/******************/

void RenderingDeviceDriverVulkan::pipeline_free(PipelineID p_pipeline) {
	vkDestroyPipeline(vk_device, (VkPipeline)p_pipeline.id, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE));
}

// ----- BINDING -----

void RenderingDeviceDriverVulkan::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_dst_first_index, VectorView<uint32_t> p_data) {
	ERR_FAIL_COND(p_data.size() > 0 && !p_data.ptr());
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	vkCmdPushConstants(command_buffer->vk_command_buffer, shader_info->vk_pipeline_layout, shader_info->vk_push_constant_stages, p_dst_first_index * sizeof(uint32_t), p_data.size() * sizeof(uint32_t), p_data.ptr());
}

// ----- CACHE -----

int RenderingDeviceDriverVulkan::caching_instance_count = 0;

bool RenderingDeviceDriverVulkan::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	MutexLock cache_lock(pipeline_cache_mutex);
	if (caching_instance_count) {
		WARN_PRINT("There's already a RenderingDeviceDriverVulkan instance doing PSO caching. Only one can at the same time. This one won't.");
		return false;
	}
	caching_instance_count++;

	constexpr size_t PIPELINE_CACHE_MAX_BYTES = 128u * 1024u * 1024u;
	pipelines_cache.current_size = 0;
	pipelines_cache.load_rejected = false;
	pipelines_cache.buffer.resize(sizeof(PipelineCacheHeader));

	// Parse outer Godot header + inner VkPipelineCacheHeaderVersionOne to protect mobile drivers from corrupt blobs.
	{
		if (p_data.is_empty()) {
			// No pre-existing cache, just create it.
		} else if (static_cast<size_t>(p_data.size()) > PIPELINE_CACHE_MAX_BYTES) {
			WARN_PRINT(vformat("Oversized Vulkan pipelines cache (%d bytes > %d MiB cap). Ignoring and rebuilding.", p_data.size(), int(PIPELINE_CACHE_MAX_BYTES / (1024u * 1024u))));
			pipelines_cache.load_rejected = true;
		} else if (p_data.size() <= (int)sizeof(PipelineCacheHeader)) {
			print_verbose("Invalid/corrupt Vulkan pipelines cache. Existing shader pipeline cache will be ignored, which may result in stuttering during gameplay.");
			pipelines_cache.load_rejected = true;
		} else {
			const PipelineCacheHeader *loaded_header = reinterpret_cast<const PipelineCacheHeader *>(p_data.ptr());
			if (loaded_header->magic != 868 + VK_PIPELINE_CACHE_HEADER_VERSION_ONE) {
				print_verbose("Invalid Vulkan pipelines cache magic number. Existing shader pipeline cache will be ignored, which may result in stuttering during gameplay.");
				pipelines_cache.load_rejected = true;
			} else {
				const uint8_t *loaded_buffer_start = p_data.ptr() + sizeof(PipelineCacheHeader);
				uint32_t loaded_buffer_size = p_data.size() - sizeof(PipelineCacheHeader);
				const PipelineCacheHeader *current_header = (PipelineCacheHeader *)pipelines_cache.buffer.ptr();
				bool inner_header_valid = false;
				if (loaded_buffer_size >= sizeof(VkPipelineCacheHeaderVersionOne)) {
					VkPipelineCacheHeaderVersionOne vk_hdr = {};
					memcpy(&vk_hdr, loaded_buffer_start, sizeof(vk_hdr));
					inner_header_valid =
							vk_hdr.headerSize >= sizeof(VkPipelineCacheHeaderVersionOne) &&
							vk_hdr.headerSize <= loaded_buffer_size &&
							vk_hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
							vk_hdr.vendorID == physical_device_properties.vendorID &&
							vk_hdr.deviceID == physical_device_properties.deviceID &&
							memcmp(vk_hdr.pipelineCacheUUID, physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
				}
				if (!inner_header_valid ||
						loaded_header->data_hash != hash_murmur3_buffer(loaded_buffer_start, loaded_buffer_size) ||
						loaded_header->data_size != loaded_buffer_size ||
						loaded_header->vendor_id != current_header->vendor_id ||
						loaded_header->device_id != current_header->device_id ||
						loaded_header->driver_version != current_header->driver_version ||
						memcmp(loaded_header->uuid, current_header->uuid, VK_UUID_SIZE) != 0 ||
						loaded_header->driver_abi != current_header->driver_abi) {
					print_verbose("Invalid Vulkan pipelines cache header. This may be due to an engine change, GPU change or graphics driver version change. Existing shader pipeline cache will be ignored, which may result in stuttering during gameplay.");
					pipelines_cache.load_rejected = true;
				} else {
					pipelines_cache.current_size = loaded_buffer_size;
					pipelines_cache.buffer = p_data;
				}
			}
		}
	}

	// Create (with self-heal retry to empty cache if the driver rejects the initial data).
	{
		VkPipelineCacheCreateInfo cache_info = {};
		cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		cache_info.initialDataSize = pipelines_cache.buffer.size() - sizeof(PipelineCacheHeader);
		cache_info.pInitialData = cache_info.initialDataSize > 0 ? (pipelines_cache.buffer.ptr() + sizeof(PipelineCacheHeader)) : nullptr;

		VkResult err = vkCreatePipelineCache(vk_device, &cache_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE), &pipelines_cache.vk_cache);
		if (err != VK_SUCCESS && cache_info.initialDataSize > 0) {
			WARN_PRINT("vkCreatePipelineCache rejected cached blob (error " + itos(err) + "); self-healing with empty cache.");
			pipelines_cache.load_rejected = true;
			pipelines_cache.current_size = 0;
			pipelines_cache.buffer.resize(sizeof(PipelineCacheHeader));
			cache_info.initialDataSize = 0;
			cache_info.pInitialData = nullptr;
			err = vkCreatePipelineCache(vk_device, &cache_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE), &pipelines_cache.vk_cache);
		}
		if (err != VK_SUCCESS) {
			WARN_PRINT("vkCreatePipelineCache failed with error " + itos(err) + ".");
			caching_instance_count--;
			return false;
		}
		// Release the loaded initial cache payload immediately after Vulkan
		// ingests it; retaining only the small header avoids holding a 50-150 MB
		// duplicate of Mali/Adreno VkPipelineCache in CPU RAM permanently.
		const uint64_t ingested_bytes = pipelines_cache.buffer.size() > (int64_t)sizeof(PipelineCacheHeader)
				? static_cast<uint64_t>(pipelines_cache.buffer.size() - sizeof(PipelineCacheHeader))
				: 0u;
		pipeline_cache_warm_load.store(ingested_bytes > 0u && !pipelines_cache.load_rejected, std::memory_order_release);
		pipeline_cache_loaded_bytes.store(ingested_bytes, std::memory_order_release);
		pipeline_cache_hits.store(0u, std::memory_order_relaxed);
		pipeline_cache_misses.store(0u, std::memory_order_relaxed);
		pipeline_cache_summary_logged.store(false, std::memory_order_release);
		if (pipelines_cache.buffer.size() > (int64_t)sizeof(PipelineCacheHeader)) {
			Vector<uint8_t> header_only;
			header_only.resize(sizeof(PipelineCacheHeader));
			memcpy(header_only.ptrw(), pipelines_cache.buffer.ptr(), sizeof(PipelineCacheHeader));
			pipelines_cache.buffer = header_only;
		}
		print_line(vformat("[PSO-Cache][Vulkan] phase=load warm=%d loaded_bytes=%d rejected=%d",
				pipeline_cache_warm_load.load(std::memory_order_relaxed) ? 1 : 0,
				int64_t(ingested_bytes),
				pipelines_cache.load_rejected ? 1 : 0));
	}

	return true;
}

void RenderingDeviceDriverVulkan::_log_pipeline_cache_summary_once(const char *p_phase, size_t p_current_bytes) {
	if (pipeline_cache_summary_logged.exchange(true, std::memory_order_acq_rel)) {
		return;
	}
	print_line(vformat("[PSO-Cache][Vulkan] phase=%s warm=%d loaded_bytes=%d hits=%d misses=%d current_bytes=%d",
			String::utf8(p_phase ? p_phase : "unknown"),
			pipeline_cache_warm_load.load(std::memory_order_relaxed) ? 1 : 0,
			int64_t(pipeline_cache_loaded_bytes.load(std::memory_order_relaxed)),
			int64_t(pipeline_cache_hits.load(std::memory_order_relaxed)),
			int64_t(pipeline_cache_misses.load(std::memory_order_relaxed)),
			int64_t(p_current_bytes)));
}

void RenderingDeviceDriverVulkan::pipeline_cache_free() {
	_join_prewarm_tasks();
	MutexLock cache_lock(pipeline_cache_mutex);
	_log_pipeline_cache_summary_once("teardown", pipelines_cache.current_size);
	DEV_ASSERT(pipelines_cache.vk_cache);

	vkDestroyPipelineCache(vk_device, pipelines_cache.vk_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
	pipelines_cache.vk_cache = VK_NULL_HANDLE;

	DEV_ASSERT(caching_instance_count > 0);
	caching_instance_count--;
}

size_t RenderingDeviceDriverVulkan::pipeline_cache_query_size() {
	MutexLock cache_lock(pipeline_cache_mutex);
	if (pipelines_cache.vk_cache == VK_NULL_HANDLE || active_pipeline_cache_users.load(std::memory_order_acquire) > 0) {
		return pipelines_cache.current_size;
	}

	VkResult err = vkGetPipelineCacheData(vk_device, pipelines_cache.vk_cache, &pipelines_cache.current_size, nullptr);
	ERR_FAIL_COND_V_MSG(err, 0, vformat("Couldn't get Vulkan pipeline cache data (VkResult error %d).", err));

	return pipelines_cache.current_size;
}

void RenderingDeviceDriverVulkan::_fill_pipeline_cache_header(PipelineCacheHeader &r_header, uint32_t p_data_size, uint64_t p_data_hash) const {
	r_header = {};
	r_header.magic = 868 + VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
	r_header.data_size = p_data_size;
	r_header.data_hash = p_data_hash;
	r_header.device_id = physical_device_properties.deviceID;
	r_header.vendor_id = physical_device_properties.vendorID;
	r_header.driver_version = physical_device_properties.driverVersion;
	memcpy(r_header.uuid, physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE);
	r_header.driver_abi = sizeof(void *);
}

bool RenderingDeviceDriverVulkan::_validate_pipeline_cache_blob(const Vector<uint8_t> &p_data, const uint8_t *&r_payload_ptr, size_t &r_payload_size) const {
	constexpr size_t PIPELINE_CACHE_MAX_BYTES = 128u * 1024u * 1024u;
	r_payload_ptr = nullptr;
	r_payload_size = 0;

	if (p_data.is_empty() || static_cast<size_t>(p_data.size()) > PIPELINE_CACHE_MAX_BYTES || p_data.size() <= (int64_t)sizeof(PipelineCacheHeader)) {
		return false;
	}
	const PipelineCacheHeader *loaded_header = reinterpret_cast<const PipelineCacheHeader *>(p_data.ptr());
	if (loaded_header->magic != 868 + VK_PIPELINE_CACHE_HEADER_VERSION_ONE) {
		return false;
	}
	const uint8_t *loaded_buffer_start = p_data.ptr() + sizeof(PipelineCacheHeader);
	const size_t loaded_buffer_size = static_cast<size_t>(p_data.size()) - sizeof(PipelineCacheHeader);
	if (loaded_buffer_size < sizeof(VkPipelineCacheHeaderVersionOne)) {
		return false;
	}
	VkPipelineCacheHeaderVersionOne vk_hdr = {};
	memcpy(&vk_hdr, loaded_buffer_start, sizeof(vk_hdr));
	const bool inner_header_valid =
			vk_hdr.headerSize >= sizeof(VkPipelineCacheHeaderVersionOne) &&
			vk_hdr.headerSize <= loaded_buffer_size &&
			vk_hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
			vk_hdr.vendorID == physical_device_properties.vendorID &&
			vk_hdr.deviceID == physical_device_properties.deviceID &&
			memcmp(vk_hdr.pipelineCacheUUID, physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
	if (!inner_header_valid ||
			loaded_header->data_size != loaded_buffer_size ||
			loaded_header->data_hash != hash_murmur3_buffer(loaded_buffer_start, loaded_buffer_size) ||
			loaded_header->vendor_id != physical_device_properties.vendorID ||
			loaded_header->device_id != physical_device_properties.deviceID ||
			loaded_header->driver_version != physical_device_properties.driverVersion ||
			memcmp(loaded_header->uuid, physical_device_properties.pipelineCacheUUID, VK_UUID_SIZE) != 0 ||
			loaded_header->driver_abi != sizeof(void *)) {
		return false;
	}
	r_payload_ptr = loaded_buffer_start;
	r_payload_size = loaded_buffer_size;
	return true;
}

Vector<uint8_t> RenderingDeviceDriverVulkan::_serialize_vk_pipeline_cache(VkPipelineCache p_vk_cache, size_t *r_actual_size, bool p_allow_reset_oversized, PipelineCacheSerializeStatus *r_status) {
	if (r_actual_size != nullptr) {
		*r_actual_size = 0;
	}
	if (r_status != nullptr) {
		*r_status = PIPELINE_CACHE_SERIALIZE_FAILED;
	}
	if (p_vk_cache == VK_NULL_HANDLE) {
		return Vector<uint8_t>();
	}

	constexpr size_t PIPELINE_CACHE_MAX_BYTES = 128u * 1024u * 1024u;
	constexpr size_t PIPELINE_CACHE_MAX_PAYLOAD_BYTES = PIPELINE_CACHE_MAX_BYTES - sizeof(PipelineCacheHeader);
	auto reset_oversized_cache = [&]() {
		if (!p_allow_reset_oversized) {
			return;
		}
		MutexLock vendor_lock(vendor_pipeline_compile_mutex);
		if (active_pipeline_cache_users.load(std::memory_order_acquire) > 0) {
			return;
		}
		VkPipelineCacheCreateInfo cache_info = {};
		cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		VkPipelineCache fresh_cache = VK_NULL_HANDLE;
		VkResult reset_err = vkCreatePipelineCache(vk_device, &cache_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE), &fresh_cache);
		if (reset_err == VK_SUCCESS && fresh_cache != VK_NULL_HANDLE) {
			vkDestroyPipelineCache(vk_device, pipelines_cache.vk_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
			pipelines_cache.vk_cache = fresh_cache;
			pipelines_cache.current_size = 0;
		}
	};

	size_t queried_size = 0;
	VkResult query_err = vkGetPipelineCacheData(vk_device, p_vk_cache, &queried_size, nullptr);
	if (query_err != VK_SUCCESS || queried_size == 0) {
		return Vector<uint8_t>();
	}
	if (queried_size + sizeof(PipelineCacheHeader) > PIPELINE_CACHE_MAX_BYTES) {
		WARN_PRINT(vformat("Vulkan pipeline cache exceeded %d MiB cap (%s bytes); refusing oversized blob.", int(PIPELINE_CACHE_MAX_BYTES / (1024u * 1024u)), uint64_t(queried_size)));
		reset_oversized_cache();
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_OVERSIZED;
		}
		return Vector<uint8_t>();
	}

	// Serialize into a local temporary buffer so pipelines_cache.buffer never
	// retains a multi-tens-of-MB duplicate in CPU RAM after serialization.
	Vector<uint8_t> out_buffer;
	out_buffer.resize(queried_size + sizeof(PipelineCacheHeader));

	size_t actual_size = queried_size;
	VkResult err = vkGetPipelineCacheData(vk_device, p_vk_cache, &actual_size, out_buffer.ptrw() + sizeof(PipelineCacheHeader));
	for (int retry = 0; err == VK_INCOMPLETE && retry < 3; ++retry) {
		size_t retry_size = 0;
		if (vkGetPipelineCacheData(vk_device, p_vk_cache, &retry_size, nullptr) != VK_SUCCESS || retry_size == 0) {
			break;
		}
		if (retry_size + sizeof(PipelineCacheHeader) > PIPELINE_CACHE_MAX_BYTES) {
			WARN_PRINT(vformat("Vulkan pipeline cache exceeded %d MiB cap during retry (%s bytes); refusing oversized blob.", int(PIPELINE_CACHE_MAX_BYTES / (1024u * 1024u)), uint64_t(retry_size)));
			reset_oversized_cache();
			if (r_status != nullptr) {
				*r_status = PIPELINE_CACHE_SERIALIZE_OVERSIZED;
			}
			return Vector<uint8_t>();
		}
		const size_t alloc_size = MIN<size_t>(PIPELINE_CACHE_MAX_PAYLOAD_BYTES, retry_size + MAX<size_t>(65536u, retry_size / 4u));
		out_buffer.resize(alloc_size + sizeof(PipelineCacheHeader));
		actual_size = alloc_size;
		err = vkGetPipelineCacheData(vk_device, p_vk_cache, &actual_size, out_buffer.ptrw() + sizeof(PipelineCacheHeader));
	}
	if (err == VK_INCOMPLETE) {
		WARN_PRINT("vkGetPipelineCacheData returned VK_INCOMPLETE after retries; refusing to persist truncated pipeline cache.");
		return Vector<uint8_t>();
	}
	ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, Vector<uint8_t>(), vformat("Couldn't get Vulkan pipeline cache data (VkResult error %d).", err));
	if (actual_size == 0) {
		return Vector<uint8_t>();
	}
	if (actual_size + sizeof(PipelineCacheHeader) > PIPELINE_CACHE_MAX_BYTES) {
		WARN_PRINT(vformat("Vulkan serialized pipeline cache exceeded %d MiB cap (%s bytes); refusing oversized blob.", int(PIPELINE_CACHE_MAX_BYTES / (1024u * 1024u)), uint64_t(actual_size)));
		reset_oversized_cache();
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_OVERSIZED;
		}
		return Vector<uint8_t>();
	}

	// Trim buffer to the exact serialized byte size so loaded_header->data_size == loaded_buffer_size always holds on reload!
	out_buffer.resize(actual_size + sizeof(PipelineCacheHeader));

	PipelineCacheHeader *header = reinterpret_cast<PipelineCacheHeader *>(out_buffer.ptrw());
	const uint64_t data_hash = hash_murmur3_buffer(out_buffer.ptr() + sizeof(PipelineCacheHeader), actual_size);
	_fill_pipeline_cache_header(*header, static_cast<uint32_t>(actual_size), data_hash);

	if (r_actual_size != nullptr) {
		*r_actual_size = actual_size;
	}
	if (r_status != nullptr) {
		*r_status = PIPELINE_CACHE_SERIALIZE_OK;
	}
	return out_buffer;
}

Vector<uint8_t> RenderingDeviceDriverVulkan::pipeline_cache_serialize() {
	return pipeline_cache_serialize_merged(Vector<uint8_t>(), nullptr);
}

Vector<uint8_t> RenderingDeviceDriverVulkan::pipeline_cache_serialize_merged(const Vector<uint8_t> &p_existing_disk_blob, PipelineCacheSerializeStatus *r_status) {
	if (r_status != nullptr) {
		*r_status = PIPELINE_CACHE_SERIALIZE_FAILED;
	}

	// Skip serialization while concurrent pipeline compilations are actively using
	// VkPipelineCache (e.g. during onPause sync flush) so we never race the driver.
	if (active_pipeline_cache_users.load(std::memory_order_acquire) > 0) {
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_BUSY;
		}
		return Vector<uint8_t>();
	}

	if (p_existing_disk_blob.is_empty()) {
		MutexLock cache_lock(pipeline_cache_mutex);
		if (active_pipeline_cache_users.load(std::memory_order_acquire) > 0) {
			if (r_status != nullptr) {
				*r_status = PIPELINE_CACHE_SERIALIZE_BUSY;
			}
			return Vector<uint8_t>();
		}
		DEV_ASSERT(pipelines_cache.vk_cache);
		size_t actual_size = 0;
		Vector<uint8_t> out_buffer = _serialize_vk_pipeline_cache(pipelines_cache.vk_cache, &actual_size, true, r_status);
		if (!out_buffer.is_empty()) {
			pipelines_cache.current_size = actual_size;
		}
		return out_buffer;
	}

	// Post-RAM-release merge path: validate the existing on-disk Vulkan cache payload,
	// ingest it into a temporary VkPipelineCache outside pipeline_cache_mutex, briefly
	// merge live pipelines_cache.vk_cache into it via vkMergePipelineCaches, then serialize
	// and destroy the temporary cache outside the lock.
	const uint8_t *disk_payload_ptr = nullptr;
	size_t disk_payload_size = 0;
	if (!_validate_pipeline_cache_blob(p_existing_disk_blob, disk_payload_ptr, disk_payload_size)) {
		WARN_PRINT("Existing on-disk Vulkan pipeline cache failed validation during post-RAM-release merge.");
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_INVALID_EXISTING;
		}
		return Vector<uint8_t>();
	}

	VkPipelineCacheCreateInfo disk_cache_info = {};
	disk_cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	disk_cache_info.initialDataSize = disk_payload_size;
	disk_cache_info.pInitialData = disk_payload_ptr;

	VkPipelineCache merged_cache = VK_NULL_HANDLE;
	VkResult create_err = vkCreatePipelineCache(vk_device, &disk_cache_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE), &merged_cache);
	if (create_err != VK_SUCCESS || merged_cache == VK_NULL_HANDLE) {
		WARN_PRINT(vformat("vkCreatePipelineCache failed while loading existing disk cache for merge (VkResult error %d).", int(create_err)));
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_INVALID_EXISTING;
		}
		return Vector<uint8_t>();
	}

	VkResult merge_err = VK_ERROR_UNKNOWN;
	bool merge_busy = false;
	{
		MutexLock cache_lock(pipeline_cache_mutex);
		if (active_pipeline_cache_users.load(std::memory_order_acquire) > 0) {
			merge_busy = true;
		} else if (pipelines_cache.vk_cache != VK_NULL_HANDLE) {
			merge_err = vkMergePipelineCaches(vk_device, merged_cache, 1, &pipelines_cache.vk_cache);
		}
	}

	if (merge_busy) {
		vkDestroyPipelineCache(vk_device, merged_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
		if (r_status != nullptr) {
			*r_status = PIPELINE_CACHE_SERIALIZE_BUSY;
		}
		return Vector<uint8_t>();
	}

	if (merge_err != VK_SUCCESS) {
		WARN_PRINT(vformat("vkMergePipelineCaches failed during post-RAM-release save (VkResult error %d).", int(merge_err)));
		vkDestroyPipelineCache(vk_device, merged_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
		return Vector<uint8_t>();
	}

	Vector<uint8_t> merged_blob = _serialize_vk_pipeline_cache(merged_cache, nullptr, false, r_status);
	vkDestroyPipelineCache(vk_device, merged_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
	return merged_blob;
}

bool RenderingDeviceDriverVulkan::pipeline_cache_wait_idle_bounded(uint32_t p_timeout_ms) {
	OS *os = OS::get_singleton();
	const uint64_t start_ms = os != nullptr ? os->get_ticks_msec() : 0u;
	while (true) {
		if (active_pipeline_compiles.load(std::memory_order_acquire) == 0 &&
				active_pipeline_cache_users.load(std::memory_order_acquire) == 0) {
			return true;
		}
		if (p_timeout_ms == 0 || os == nullptr) {
			return false;
		}
		const uint64_t now_ms = os->get_ticks_msec();
		if (now_ms >= start_ms && (now_ms - start_ms) >= p_timeout_ms) {
			return false;
		}
		os->delay_usec(2000);
	}
}

void RenderingDeviceDriverVulkan::pipeline_cache_wait_pending_tasks() {
	(void)pipeline_cache_wait_idle_bounded(800u);
}

bool RenderingDeviceDriverVulkan::pipeline_cache_release_ram() {
#ifdef ANDROID_ENABLED
	if (active_pipeline_compiles.load(std::memory_order_acquire) > 0 ||
			active_pipeline_cache_users.load(std::memory_order_acquire) > 0 ||
			prewarm_dirty_pipelines.load(std::memory_order_acquire) > 0) {
		return false;
	}

	VkPipelineCache old_cache = VK_NULL_HANDLE;
	size_t released_bytes = 0u;
	{
		MutexLock cache_lock(pipeline_cache_mutex);
		MutexLock vendor_lock(vendor_pipeline_compile_mutex);
		if (pipelines_cache.vk_cache == VK_NULL_HANDLE ||
				active_pipeline_compiles.load(std::memory_order_acquire) > 0 ||
				active_pipeline_cache_users.load(std::memory_order_acquire) > 0 ||
				prewarm_dirty_pipelines.load(std::memory_order_acquire) > 0) {
			return false;
		}

		VkPipelineCacheCreateInfo cache_info = {};
		cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		VkPipelineCache fresh_cache = VK_NULL_HANDLE;
		VkResult err = vkCreatePipelineCache(vk_device, &cache_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE), &fresh_cache);
		if (err != VK_SUCCESS || fresh_cache == VK_NULL_HANDLE) {
			WARN_PRINT("Failed to recreate empty Vulkan pipeline cache after RAM release (VkResult error " + itos(err) + ").");
			return false;
		}

		old_cache = pipelines_cache.vk_cache;
		released_bytes = pipelines_cache.current_size;
		pipelines_cache.vk_cache = fresh_cache;
		pipelines_cache.current_size = 0;
	}
	{
		MutexLock prewarm_lock(prewarm_mutex);
		prewarmed_container_hashes.clear();
	}

	if (old_cache != VK_NULL_HANDLE) {
		vkDestroyPipelineCache(vk_device, old_cache, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_CACHE));
	}
	_log_pipeline_cache_summary_once("release_ram", released_bytes);
	_android_purge_scudo_now();
	print_verbose("Released post-warmup Vulkan VkPipelineCache RAM and purged Scudo arenas.");
	return true;
#else
	return false;
#endif
}

void RenderingDeviceDriverVulkan::purge_compiler_heap() {
#ifdef ANDROID_ENABLED
	_android_purge_scudo_now();
#endif
}

uint64_t RenderingDeviceDriverVulkan::shader_trim_cached_ir() {
#ifdef ANDROID_ENABLED
	if (pipeline_cache_has_active_compiles()) {
		return 0;
	}
	const bool is_qualcomm = (physical_device_properties.vendorID == RenderingContextDriver::Vendor::VENDOR_QUALCOMM);
	uint64_t freed_bytes = 0;
	LocalVector<ShaderInfo *> cleared_shaders;
	{
		std::unique_lock<std::shared_mutex> respv_lock(respv_shaders_mutex);
		if (pipeline_cache_has_active_compiles()) {
			return 0;
		}
		for (ShaderInfo *shader_info : respv_tracked_shaders) {
			if (shader_info == nullptr) {
				continue;
			}
			if (is_qualcomm && shader_info->name.begins_with("TileLightingPassShaderRD:")) {
				continue;
			}
			for (uint32_t i = 0; i < shader_info->respv_stage_shaders.size(); i++) {
				if (!shader_info->respv_stage_shaders[i].empty()) {
					freed_bytes += _vulkan_respv_shader_bytes(shader_info->respv_stage_shaders[i]);
				}
			}
			shader_info->respv_stage_shaders.reset();
			cleared_shaders.push_back(shader_info);
		}
		for (uint32_t i = 0; i < cleared_shaders.size(); i++) {
			respv_tracked_shaders.erase(cleared_shaders[i]);
		}
	}
	if (freed_bytes > 0) {
		print_verbose(vformat("Trimmed %d bytes of cached re-spirv IR across %d Vulkan shaders.", int64_t(freed_bytes), int64_t(cleared_shaders.size())));
	}
	return freed_bytes;
#else
	return 0;
#endif
}

/*******************/
/**** RENDERING ****/
/*******************/

// ----- SUBPASS -----

// RDD::AttachmentLoadOp == VkAttachmentLoadOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_CLEAR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE));

// RDD::AttachmentStoreOp == VkAttachmentStoreOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_STORE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE));

// Assuming Vulkan and RDD's are backed by uint32_t in:
// - VkSubpassDescription2::pPreserveAttachments and RDD::Subpass::preserve_attachments.
// - VkRenderPassCreateInfo2KHR::pCorrelatedViewMasks and p_view_correlation_mask.

static void _attachment_reference_to_vk(const RDD::AttachmentReference &p_attachment_reference, VkAttachmentReference2KHR *r_vk_attachment_reference) {
	*r_vk_attachment_reference = {};
	r_vk_attachment_reference->sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2_KHR;
	r_vk_attachment_reference->attachment = p_attachment_reference.attachment;
	r_vk_attachment_reference->layout = RD_TO_VK_LAYOUT[p_attachment_reference.layout];
	r_vk_attachment_reference->aspectMask = (VkImageAspectFlags)p_attachment_reference.aspect;
}

RDD::RenderPassID RenderingDeviceDriverVulkan::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	ERR_FAIL_COND_V((p_attachments.size() > 0 && !p_attachments.ptr()) || (p_subpasses.size() > 0 && !p_subpasses.ptr()) || (p_subpass_dependencies.size() > 0 && !p_subpass_dependencies.ptr()), RenderPassID());
	ERR_FAIL_COND_V(p_view_count == 0 || p_view_count > 31, RenderPassID());

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		ERR_FAIL_INDEX_V(p_attachments[i].format, DATA_FORMAT_MAX, RenderPassID());
		ERR_FAIL_INDEX_V(p_attachments[i].samples, TEXTURE_SAMPLES_MAX, RenderPassID());
		ERR_FAIL_INDEX_V(p_attachments[i].initial_layout, TEXTURE_LAYOUT_MAX, RenderPassID());
		ERR_FAIL_INDEX_V(p_attachments[i].final_layout, TEXTURE_LAYOUT_MAX, RenderPassID());
	}
	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		for (uint32_t j = 0; j < p_subpasses[i].input_references.size(); j++) {
			ERR_FAIL_INDEX_V(p_subpasses[i].input_references[j].layout, TEXTURE_LAYOUT_MAX, RenderPassID());
		}
		for (uint32_t j = 0; j < p_subpasses[i].color_references.size(); j++) {
			ERR_FAIL_INDEX_V(p_subpasses[i].color_references[j].layout, TEXTURE_LAYOUT_MAX, RenderPassID());
		}
		for (uint32_t j = 0; j < p_subpasses[i].resolve_references.size(); j++) {
			ERR_FAIL_INDEX_V(p_subpasses[i].resolve_references[j].layout, TEXTURE_LAYOUT_MAX, RenderPassID());
		}
		if (p_subpasses[i].depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			ERR_FAIL_INDEX_V(p_subpasses[i].depth_stencil_reference.layout, TEXTURE_LAYOUT_MAX, RenderPassID());
		}
	}
	if (p_fragment_density_map_attachment.attachment != AttachmentReference::UNUSED) {
		ERR_FAIL_INDEX_V(p_fragment_density_map_attachment.layout, TEXTURE_LAYOUT_MAX, RenderPassID());
	}

	// These are only used if we use multiview but we need to define them in scope.
	const uint32_t view_mask = (1 << p_view_count) - 1;
	const uint32_t correlation_mask = (1 << p_view_count) - 1;

	VkAttachmentDescription2KHR *vk_attachments = ALLOCA_ARRAY(VkAttachmentDescription2KHR, p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		vk_attachments[i] = {};
		vk_attachments[i].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2_KHR;
		vk_attachments[i].format = RD_TO_VK_FORMAT[p_attachments[i].format];
		vk_attachments[i].samples = _ensure_supported_sample_count(p_attachments[i].samples);
		vk_attachments[i].loadOp = (VkAttachmentLoadOp)p_attachments[i].load_op;
		vk_attachments[i].storeOp = (VkAttachmentStoreOp)p_attachments[i].store_op;
		vk_attachments[i].stencilLoadOp = (VkAttachmentLoadOp)p_attachments[i].stencil_load_op;
		vk_attachments[i].stencilStoreOp = (VkAttachmentStoreOp)p_attachments[i].stencil_store_op;
		vk_attachments[i].initialLayout = RD_TO_VK_LAYOUT[p_attachments[i].initial_layout];
		vk_attachments[i].finalLayout = RD_TO_VK_LAYOUT[p_attachments[i].final_layout];
	}

	VkSubpassDescription2KHR *vk_subpasses = ALLOCA_ARRAY(VkSubpassDescription2KHR, p_subpasses.size());
	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		VkAttachmentReference2KHR *vk_subpass_input_attachments = ALLOCA_ARRAY(VkAttachmentReference2KHR, p_subpasses[i].input_references.size());
		for (uint32_t j = 0; j < p_subpasses[i].input_references.size(); j++) {
			_attachment_reference_to_vk(p_subpasses[i].input_references[j], &vk_subpass_input_attachments[j]);
		}

		VkAttachmentReference2KHR *vk_subpass_color_attachments = ALLOCA_ARRAY(VkAttachmentReference2KHR, p_subpasses[i].color_references.size());
		for (uint32_t j = 0; j < p_subpasses[i].color_references.size(); j++) {
			_attachment_reference_to_vk(p_subpasses[i].color_references[j], &vk_subpass_color_attachments[j]);
		}

		VkAttachmentReference2KHR *vk_subpass_resolve_attachments = ALLOCA_ARRAY(VkAttachmentReference2KHR, p_subpasses[i].resolve_references.size());
		for (uint32_t j = 0; j < p_subpasses[i].resolve_references.size(); j++) {
			_attachment_reference_to_vk(p_subpasses[i].resolve_references[j], &vk_subpass_resolve_attachments[j]);
		}

		VkAttachmentReference2KHR *vk_subpass_depth_stencil_attachment = nullptr;
		if (p_subpasses[i].depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			vk_subpass_depth_stencil_attachment = ALLOCA_SINGLE(VkAttachmentReference2KHR);
			_attachment_reference_to_vk(p_subpasses[i].depth_stencil_reference, vk_subpass_depth_stencil_attachment);
		}

		vk_subpasses[i] = {};
		vk_subpasses[i].sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2_KHR;
		vk_subpasses[i].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		vk_subpasses[i].viewMask = p_view_count == 1 ? 0 : view_mask;
		vk_subpasses[i].inputAttachmentCount = p_subpasses[i].input_references.size();
		vk_subpasses[i].pInputAttachments = vk_subpass_input_attachments;
		vk_subpasses[i].colorAttachmentCount = p_subpasses[i].color_references.size();
		vk_subpasses[i].pColorAttachments = vk_subpass_color_attachments;
		vk_subpasses[i].pResolveAttachments = vk_subpass_resolve_attachments;
		vk_subpasses[i].pDepthStencilAttachment = vk_subpass_depth_stencil_attachment;
		vk_subpasses[i].preserveAttachmentCount = p_subpasses[i].preserve_attachments.size();
		vk_subpasses[i].pPreserveAttachments = p_subpasses[i].preserve_attachments.ptr();

		// Fragment shading rate.
		if (fsr_capabilities.attachment_supported && p_subpasses[i].fragment_shading_rate_reference.attachment != AttachmentReference::UNUSED) {
			VkAttachmentReference2KHR *vk_subpass_fsr_attachment = ALLOCA_SINGLE(VkAttachmentReference2KHR);
			*vk_subpass_fsr_attachment = {};
			vk_subpass_fsr_attachment->sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2_KHR;
			vk_subpass_fsr_attachment->attachment = p_subpasses[i].fragment_shading_rate_reference.attachment;
			vk_subpass_fsr_attachment->layout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;

			VkFragmentShadingRateAttachmentInfoKHR *vk_fsr_info = ALLOCA_SINGLE(VkFragmentShadingRateAttachmentInfoKHR);
			*vk_fsr_info = {};
			vk_fsr_info->sType = VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR;
			vk_fsr_info->pNext = vk_subpasses[i].pNext;
			vk_fsr_info->pFragmentShadingRateAttachment = vk_subpass_fsr_attachment;
			vk_fsr_info->shadingRateAttachmentTexelSize.width = p_subpasses[i].fragment_shading_rate_texel_size.x;
			vk_fsr_info->shadingRateAttachmentTexelSize.height = p_subpasses[i].fragment_shading_rate_texel_size.y;

			vk_subpasses[i].pNext = vk_fsr_info;
		}

		// Depth resolve.
		if (framebuffer_depth_resolve && p_subpasses[i].depth_resolve_reference.attachment != AttachmentReference::UNUSED) {
			VkAttachmentReference2KHR *vk_subpass_depth_resolve_attachment = ALLOCA_SINGLE(VkAttachmentReference2KHR);
			*vk_subpass_depth_resolve_attachment = {};
			vk_subpass_depth_resolve_attachment->sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2_KHR;
			vk_subpass_depth_resolve_attachment->attachment = p_subpasses[i].depth_resolve_reference.attachment;
			vk_subpass_depth_resolve_attachment->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

			VkSubpassDescriptionDepthStencilResolveKHR *vk_depth_resolve_info = ALLOCA_SINGLE(VkSubpassDescriptionDepthStencilResolveKHR);
			*vk_depth_resolve_info = {};
			vk_depth_resolve_info->sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
			vk_depth_resolve_info->pNext = vk_subpasses[i].pNext;
			vk_depth_resolve_info->depthResolveMode = VK_RESOLVE_MODE_MAX_BIT_KHR;
			vk_depth_resolve_info->stencilResolveMode = VK_RESOLVE_MODE_NONE_KHR; // we don't resolve our stencil (for now)
			vk_depth_resolve_info->pDepthStencilResolveAttachment = vk_subpass_depth_resolve_attachment;

			vk_subpasses[i].pNext = vk_depth_resolve_info;
		}
	}

	VkSubpassDependency2KHR *vk_subpass_dependencies = ALLOCA_ARRAY(VkSubpassDependency2KHR, p_subpass_dependencies.size());
	for (uint32_t i = 0; i < p_subpass_dependencies.size(); i++) {
		vk_subpass_dependencies[i] = {};
		vk_subpass_dependencies[i].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
		vk_subpass_dependencies[i].srcSubpass = p_subpass_dependencies[i].src_subpass;
		vk_subpass_dependencies[i].dstSubpass = p_subpass_dependencies[i].dst_subpass;
		vk_subpass_dependencies[i].srcStageMask = _rd_to_vk_pipeline_stages(p_subpass_dependencies[i].src_stages);
		vk_subpass_dependencies[i].dstStageMask = _rd_to_vk_pipeline_stages(p_subpass_dependencies[i].dst_stages);
		vk_subpass_dependencies[i].srcAccessMask = _rd_to_vk_access_flags(p_subpass_dependencies[i].src_access);
		vk_subpass_dependencies[i].dstAccessMask = _rd_to_vk_access_flags(p_subpass_dependencies[i].dst_access);
		if (p_subpass_dependencies[i].is_by_region) {
			vk_subpass_dependencies[i].dependencyFlags |= VK_DEPENDENCY_BY_REGION_BIT;
			if (p_view_count > 1) {
				vk_subpass_dependencies[i].dependencyFlags |= VK_DEPENDENCY_VIEW_LOCAL_BIT;
			}
		}
	}

	VkRenderPassCreateInfo2KHR create_info = {};
	create_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2_KHR;
	create_info.attachmentCount = p_attachments.size();
	create_info.pAttachments = vk_attachments;
	create_info.subpassCount = p_subpasses.size();
	create_info.pSubpasses = vk_subpasses;
	create_info.dependencyCount = p_subpass_dependencies.size();
	create_info.pDependencies = vk_subpass_dependencies;
	create_info.correlatedViewMaskCount = p_view_count == 1 ? 0 : 1;
	create_info.pCorrelatedViewMasks = p_view_count == 1 ? nullptr : &correlation_mask;

	// Multiview.
	if (p_view_count > 1 && device_functions.CreateRenderPass2KHR == nullptr) {
		// This is only required when not using vkCreateRenderPass2.
		// We add it if vkCreateRenderPass2KHR is not supported,
		// resulting this in being passed to our vkCreateRenderPass fallback.

		uint32_t *vk_view_masks = ALLOCA_ARRAY(uint32_t, p_subpasses.size());
		for (uint32_t i = 0; i < p_subpasses.size(); i++) {
			vk_view_masks[i] = view_mask;
		}

		VkRenderPassMultiviewCreateInfo *multiview_create_info = ALLOCA_SINGLE(VkRenderPassMultiviewCreateInfo);
		*multiview_create_info = {};
		multiview_create_info->sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO;
		multiview_create_info->subpassCount = p_subpasses.size();
		multiview_create_info->pViewMasks = vk_view_masks;
		multiview_create_info->correlationMaskCount = 1;
		multiview_create_info->pCorrelationMasks = &correlation_mask;

		create_info.pNext = multiview_create_info;
	}

	// Fragment density map.
	bool uses_fragment_density_map = fdm_capabilities.attachment_supported && p_fragment_density_map_attachment.attachment != AttachmentReference::UNUSED;
	if (uses_fragment_density_map) {
		VkRenderPassFragmentDensityMapCreateInfoEXT *vk_fdm_info = ALLOCA_SINGLE(VkRenderPassFragmentDensityMapCreateInfoEXT);
		vk_fdm_info->sType = VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT;
		vk_fdm_info->fragmentDensityMapAttachment.attachment = p_fragment_density_map_attachment.attachment;
		vk_fdm_info->fragmentDensityMapAttachment.layout = RD_TO_VK_LAYOUT[p_fragment_density_map_attachment.layout];
		vk_fdm_info->pNext = create_info.pNext;
		create_info.pNext = vk_fdm_info;
	}

	VkRenderPass vk_render_pass = VK_NULL_HANDLE;
	VkResult res = _create_render_pass(vk_device, &create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_RENDER_PASS), &vk_render_pass);
	ERR_FAIL_COND_V_MSG(res, RenderPassID(), vformat("Couldn't create Vulkan render pass (VkResult error %d).", res));

	RenderPassInfo *render_pass = VersatileResource::allocate<RenderPassInfo>(resources_allocator);
	render_pass->vk_render_pass = vk_render_pass;
	render_pass->uses_fragment_density_map = uses_fragment_density_map;
	return RenderPassID(render_pass);
}

void RenderingDeviceDriverVulkan::render_pass_free(RenderPassID p_render_pass) {
	RenderPassInfo *render_pass = (RenderPassInfo *)(p_render_pass.id);
	vkDestroyRenderPass(vk_device, render_pass->vk_render_pass, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_RENDER_PASS));
	VersatileResource::free<RenderPassInfo>(resources_allocator, render_pass);
}

// ----- COMMANDS -----

static_assert(ARRAYS_COMPATIBLE_FIELDWISE(RDD::RenderPassClearValue, VkClearValue));

void RenderingDeviceDriverVulkan::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	ERR_FAIL_COND(p_clear_values.size() > 0 && !p_clear_values.ptr());
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	RenderPassInfo *render_pass = (RenderPassInfo *)(p_render_pass.id);
	Framebuffer *framebuffer = (Framebuffer *)(p_framebuffer.id);

	if (framebuffer->swap_chain_acquired) {
		// Insert a barrier to wait for the acquisition of the framebuffer before the render pass begins.
		VkImageMemoryBarrier image_barrier = {};
		image_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		image_barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		image_barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		image_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		image_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		image_barrier.image = framebuffer->swap_chain_image;
		image_barrier.subresourceRange = framebuffer->swap_chain_image_subresource_range;
		vkCmdPipelineBarrier(command_buffer->vk_command_buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &image_barrier);
		framebuffer->swap_chain_acquired = false;
		command_buffer->uses_swap_chain_framebuffer = true;
	}

	VkRenderPassBeginInfo render_pass_begin = {};
	render_pass_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	render_pass_begin.renderPass = render_pass->vk_render_pass;
	render_pass_begin.framebuffer = framebuffer->vk_framebuffer;

	render_pass_begin.renderArea.offset.x = p_rect.position.x;
	render_pass_begin.renderArea.offset.y = p_rect.position.y;
	render_pass_begin.renderArea.extent.width = p_rect.size.x;
	render_pass_begin.renderArea.extent.height = p_rect.size.y;

	render_pass_begin.clearValueCount = p_clear_values.size();
	render_pass_begin.pClearValues = (const VkClearValue *)p_clear_values.ptr();

	VkSubpassContents vk_subpass_contents = p_cmd_buffer_type == COMMAND_BUFFER_TYPE_PRIMARY ? VK_SUBPASS_CONTENTS_INLINE : VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
	vkCmdBeginRenderPass(command_buffer->vk_command_buffer, &render_pass_begin, vk_subpass_contents);

	command_buffer->active_framebuffer = framebuffer;
	command_buffer->active_render_pass = render_pass;

#if PRINT_NATIVE_COMMANDS
	print_line(vformat("vkCmdBeginRenderPass Pass 0x%uX Framebuffer 0x%uX", p_render_pass.id, p_framebuffer.id));
#endif
}

void RenderingDeviceDriverVulkan::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)(p_cmd_buffer.id);
	DEV_ASSERT(command_buffer->active_framebuffer != nullptr && "A framebuffer must be active.");
	DEV_ASSERT(command_buffer->active_render_pass != nullptr && "A render pass must be active.");

	if (device_functions.EndRenderPass2KHR != nullptr && fdm_capabilities.offset_supported && command_buffer->active_render_pass->uses_fragment_density_map) {
		LocalVector<VkOffset2D> fragment_density_offsets;
		if (VulkanHooks::get_singleton() != nullptr) {
			VulkanHooks::get_singleton()->get_fragment_density_offsets(fragment_density_offsets, fdm_capabilities.offset_granularity);
		}
		if (fragment_density_offsets.size() > 0) {
			VkSubpassFragmentDensityMapOffsetEndInfoQCOM offset_info = {};
			offset_info.sType = VK_STRUCTURE_TYPE_SUBPASS_FRAGMENT_DENSITY_MAP_OFFSET_END_INFO_QCOM;
			offset_info.pFragmentDensityOffsets = fragment_density_offsets.ptr();
			offset_info.fragmentDensityOffsetCount = fragment_density_offsets.size();

			VkSubpassEndInfo subpass_end_info = {};
			subpass_end_info.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO;
			subpass_end_info.pNext = &offset_info;

			device_functions.EndRenderPass2KHR(command_buffer->vk_command_buffer, &subpass_end_info);
		} else {
			vkCmdEndRenderPass(command_buffer->vk_command_buffer);
		}
	} else {
		vkCmdEndRenderPass(command_buffer->vk_command_buffer);
	}

	command_buffer->active_render_pass = nullptr;
	command_buffer->active_framebuffer = nullptr;

#if PRINT_NATIVE_COMMANDS
	print_line("vkCmdEndRenderPass");
#endif
}

void RenderingDeviceDriverVulkan::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	VkSubpassContents vk_subpass_contents = p_cmd_buffer_type == COMMAND_BUFFER_TYPE_PRIMARY ? VK_SUBPASS_CONTENTS_INLINE : VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
	vkCmdNextSubpass(command_buffer->vk_command_buffer, vk_subpass_contents);
}

void RenderingDeviceDriverVulkan::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	ERR_FAIL_COND(p_viewports.size() > 0 && !p_viewports.ptr());
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	VkViewport *vk_viewports = ALLOCA_ARRAY(VkViewport, p_viewports.size());
	for (uint32_t i = 0; i < p_viewports.size(); i++) {
		vk_viewports[i] = {};
		vk_viewports[i].x = p_viewports[i].position.x;
		vk_viewports[i].y = p_viewports[i].position.y;
		vk_viewports[i].width = p_viewports[i].size.x;
		vk_viewports[i].height = p_viewports[i].size.y;
		vk_viewports[i].minDepth = 0.0f;
		vk_viewports[i].maxDepth = 1.0f;
	}
	vkCmdSetViewport(command_buffer->vk_command_buffer, 0, p_viewports.size(), vk_viewports);
}

void RenderingDeviceDriverVulkan::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	ERR_FAIL_COND(p_scissors.size() > 0 && !p_scissors.ptr());
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdSetScissor(command_buffer->vk_command_buffer, 0, p_scissors.size(), (VkRect2D *)p_scissors.ptr());
}

void RenderingDeviceDriverVulkan::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	ERR_FAIL_COND(p_attachment_clears.size() > 0 && !p_attachment_clears.ptr());
	ERR_FAIL_COND(p_rects.size() > 0 && !p_rects.ptr());
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;

	VkClearAttachment *vk_clears = ALLOCA_ARRAY(VkClearAttachment, p_attachment_clears.size());
	for (uint32_t i = 0; i < p_attachment_clears.size(); i++) {
		vk_clears[i] = {};
		memcpy(&vk_clears[i].clearValue, &p_attachment_clears[i].value, sizeof(VkClearValue));
		vk_clears[i].colorAttachment = p_attachment_clears[i].color_attachment;
		vk_clears[i].aspectMask = p_attachment_clears[i].aspect;
	}

	VkClearRect *vk_rects = ALLOCA_ARRAY(VkClearRect, p_rects.size());
	for (uint32_t i = 0; i < p_rects.size(); i++) {
		vk_rects[i] = {};
		vk_rects[i].rect.offset.x = p_rects[i].position.x;
		vk_rects[i].rect.offset.y = p_rects[i].position.y;
		vk_rects[i].rect.extent.width = p_rects[i].size.x;
		vk_rects[i].rect.extent.height = p_rects[i].size.y;
		vk_rects[i].baseArrayLayer = 0;
		vk_rects[i].layerCount = 1;
	}

	vkCmdClearAttachments(command_buffer->vk_command_buffer, p_attachment_clears.size(), vk_clears, p_rects.size(), vk_rects);
}

void RenderingDeviceDriverVulkan::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)p_pipeline.id);
}

void RenderingDeviceDriverVulkan::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	ERR_FAIL_COND(p_set_count > 0 && (!p_uniform_sets.ptr() || p_uniform_sets.size() < p_set_count));
	if (p_set_count == 0) {
		return;
	}

	VkDescriptorSet stack_sets[16];
	LocalVector<VkDescriptorSet> heap_sets;
	VkDescriptorSet *sets = stack_sets;
	if (unlikely(p_set_count > 16u)) {
		heap_sets.resize(p_set_count);
		sets = heap_sets.ptr();
	}

	uint32_t dynamic_offsets[MAX_DYNAMIC_BUFFERS];
	uint32_t shift = 0u;
	uint32_t curr_dynamic_offset = 0u;

	for (uint32_t i = 0; i < p_set_count; i++) {
		const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[i].id;

		sets[i] = usi->vk_descriptor_set;

		// At this point this assert should already have been validated.
		DEV_ASSERT(curr_dynamic_offset + usi->dynamic_buffers.size() <= MAX_DYNAMIC_BUFFERS);

		const uint32_t dynamic_offset_count = usi->dynamic_buffers.size();
		for (uint32_t j = 0u; j < dynamic_offset_count; ++j) {
			const uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xFu;
			shift += 4u;
			dynamic_offsets[curr_dynamic_offset++] = uint32_t(frame_idx * usi->dynamic_buffers[j]->size);
		}
	}

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	vkCmdBindDescriptorSets(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, shader_info->vk_pipeline_layout, p_first_set_index, p_set_count, sets, curr_dynamic_offset, dynamic_offsets);
}

void RenderingDeviceDriverVulkan::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdDraw(command_buffer->vk_command_buffer, p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverVulkan::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdDrawIndexed(command_buffer->vk_command_buffer, p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverVulkan::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_indirect_buffer.id;
	if (p_draw_count > 1u && (!requested_device_features.multiDrawIndirect || p_draw_count > physical_device_properties.limits.maxDrawIndirectCount)) {
		for (uint32_t i = 0; i < p_draw_count; ++i) {
			vkCmdDrawIndexedIndirect(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset + uint64_t(i) * uint64_t(p_stride), 1u, p_stride);
		}
		return;
	}
	vkCmdDrawIndexedIndirect(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset, p_draw_count, p_stride);
}

void RenderingDeviceDriverVulkan::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_NULL_MSG(device_functions.CmdDrawIndexedIndirectCount, "vkCmdDrawIndexedIndirectCount is not supported on this Vulkan device.");
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *indirect_buf_info = (const BufferInfo *)p_indirect_buffer.id;
	const BufferInfo *count_buf_info = (const BufferInfo *)p_count_buffer.id;
	device_functions.CmdDrawIndexedIndirectCount(command_buffer->vk_command_buffer, indirect_buf_info->vk_buffer, p_offset, count_buf_info->vk_buffer, p_count_buffer_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverVulkan::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_indirect_buffer.id;
	vkCmdDrawIndirect(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset, p_draw_count, p_stride);
}

void RenderingDeviceDriverVulkan::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_NULL_MSG(device_functions.CmdDrawIndirectCount, "vkCmdDrawIndirectCount is not supported on this Vulkan device.");
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *indirect_buf_info = (const BufferInfo *)p_indirect_buffer.id;
	const BufferInfo *count_buf_info = (const BufferInfo *)p_count_buffer.id;
	device_functions.CmdDrawIndirectCount(command_buffer->vk_command_buffer, indirect_buf_info->vk_buffer, p_offset, count_buf_info->vk_buffer, p_count_buffer_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverVulkan::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	ERR_FAIL_COND(p_binding_count > 0 && (!p_buffers || !p_offsets));
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	VkBuffer *vk_buffers = ALLOCA_ARRAY(VkBuffer, p_binding_count);
	uint64_t *vk_offsets = ALLOCA_ARRAY(uint64_t, p_binding_count);
	for (uint32_t i = 0; i < p_binding_count; i++) {
		const BufferInfo *buf_info = (const BufferInfo *)p_buffers[i].id;
		uint64_t offset = p_offsets[i];
		if (buf_info->is_dynamic()) {
			uint64_t frame_idx = p_dynamic_offsets & 0x3; // Assuming max 4 frames.
			p_dynamic_offsets >>= 2;
			offset += frame_idx * buf_info->size;
		}
		vk_buffers[i] = ((const BufferInfo *)p_buffers[i].id)->vk_buffer;
		vk_offsets[i] = offset;
	}
	vkCmdBindVertexBuffers(command_buffer->vk_command_buffer, 0, p_binding_count, vk_buffers, vk_offsets);
}

static uint32_t _index_buffer_format_value(const RDD::IndexBufferFormat *p_format) {
	static_assert(sizeof(RDD::IndexBufferFormat) == sizeof(uint32_t));
	uint32_t value = 0;
	memcpy(&value, p_format, sizeof(value));
	return value;
}

void RenderingDeviceDriverVulkan::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	const uint32_t format = _index_buffer_format_value(&p_format);
	ERR_FAIL_COND(format > INDEX_BUFFER_FORMAT_UINT32);
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	vkCmdBindIndexBuffer(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset, format == INDEX_BUFFER_FORMAT_UINT16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
}

void RenderingDeviceDriverVulkan::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdSetBlendConstants(command_buffer->vk_command_buffer, p_constants.components);
}

void RenderingDeviceDriverVulkan::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdSetLineWidth(command_buffer->vk_command_buffer, p_width);
}

// ----- PIPELINE -----

static const VkPrimitiveTopology RD_TO_VK_PRIMITIVE[RDD::RENDER_PRIMITIVE_MAX] = {
	VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
	VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
	VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY,
	VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
	VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	VK_PRIMITIVE_TOPOLOGY_PATCH_LIST,
};

// RDD::PolygonCullMode == VkCullModeFlagBits.
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_DISABLED, VK_CULL_MODE_NONE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_FRONT, VK_CULL_MODE_FRONT_BIT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_BACK, VK_CULL_MODE_BACK_BIT));

// RDD::StencilOperation == VkStencilOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_ZERO, VK_STENCIL_OP_ZERO));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_INCREMENT_AND_CLAMP));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INVERT, VK_STENCIL_OP_INVERT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_INCREMENT_AND_WRAP));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_DECREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP));

// RDD::LogicOperation == VkLogicOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_CLEAR, VK_LOGIC_OP_CLEAR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_AND, VK_LOGIC_OP_AND));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_AND_REVERSE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_COPY, VK_LOGIC_OP_COPY));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_AND_INVERTED, VK_LOGIC_OP_AND_INVERTED));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_NO_OP, VK_LOGIC_OP_NO_OP));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_XOR, VK_LOGIC_OP_XOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_OR, VK_LOGIC_OP_OR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_NOR, VK_LOGIC_OP_NOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_EQUIVALENT, VK_LOGIC_OP_EQUIVALENT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_INVERT, VK_LOGIC_OP_INVERT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_OR_REVERSE, VK_LOGIC_OP_OR_REVERSE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_COPY_INVERTED, VK_LOGIC_OP_COPY_INVERTED));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_OR_INVERTED, VK_LOGIC_OP_OR_INVERTED));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_NAND, VK_LOGIC_OP_NAND));
static_assert(ENUM_MEMBERS_EQUAL(RDD::LOGIC_OP_SET, VK_LOGIC_OP_SET));

// RDD::BlendFactor == VkBlendFactor.
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ZERO));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_SRC_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_DST_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_DST_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_CONSTANT_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_CONSTANT_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_SRC1_ALPHA));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA));

// RDD::BlendOperation == VkBlendOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_ADD, VK_BLEND_OP_ADD));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_SUBTRACT, VK_BLEND_OP_SUBTRACT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_MINIMUM, VK_BLEND_OP_MIN));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_MAXIMUM, VK_BLEND_OP_MAX));

RDD::PipelineID RenderingDeviceDriverVulkan::render_pipeline_create(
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
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	ERR_FAIL_COND_V((p_color_attachments.size() > 0 && !p_color_attachments.ptr()) || (p_specialization_constants.size() > 0 && !p_specialization_constants.ptr()), PipelineID());
	ERR_FAIL_INDEX_V(p_render_primitive, RENDER_PRIMITIVE_MAX, PipelineID());
	ERR_FAIL_INDEX_V(p_multisample_state.sample_count, TEXTURE_SAMPLES_MAX, PipelineID());

	// Vertex.
	const VkPipelineVertexInputStateCreateInfo *vertex_input_state_create_info = nullptr;
	if (p_vertex_format.id) {
		const VertexFormatInfo *vf_info = (const VertexFormatInfo *)p_vertex_format.id;
		vertex_input_state_create_info = &vf_info->vk_create_info;
	} else {
		VkPipelineVertexInputStateCreateInfo *null_vertex_input_state = ALLOCA_SINGLE(VkPipelineVertexInputStateCreateInfo);
		*null_vertex_input_state = {};
		null_vertex_input_state->sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vertex_input_state_create_info = null_vertex_input_state;
	}

	// Input assembly.
	VkPipelineInputAssemblyStateCreateInfo input_assembly_create_info = {};
	input_assembly_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	input_assembly_create_info.topology = RD_TO_VK_PRIMITIVE[p_render_primitive];
	input_assembly_create_info.primitiveRestartEnable = (p_render_primitive == RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX);

	// Tessellation.
	VkPipelineTessellationStateCreateInfo tessellation_create_info = {};
	tessellation_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
	ERR_FAIL_COND_V_MSG(
			physical_device_properties.limits.maxTessellationPatchSize > 0 && (p_rasterization_state.patch_control_points < 1 || p_rasterization_state.patch_control_points > physical_device_properties.limits.maxTessellationPatchSize),
			PipelineID(),
			vformat("Invalid Vulkan tessellation patch control point count: %d. It must be between 1 and %d.",
					p_rasterization_state.patch_control_points,
					physical_device_properties.limits.maxTessellationPatchSize));
	tessellation_create_info.patchControlPoints = p_rasterization_state.patch_control_points;

	// Viewport.
	VkPipelineViewportStateCreateInfo viewport_state_create_info = {};
	viewport_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport_state_create_info.viewportCount = 1; // If VR extensions are supported at some point, this will have to be customizable in the framebuffer format.
	viewport_state_create_info.scissorCount = 1;

	// Rasterization.
	VkPipelineRasterizationStateCreateInfo rasterization_state_create_info = {};
	rasterization_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterization_state_create_info.depthClampEnable = p_rasterization_state.enable_depth_clamp && physical_device_features.depthClamp;
	rasterization_state_create_info.rasterizerDiscardEnable = p_rasterization_state.discard_primitives;
	rasterization_state_create_info.polygonMode = p_rasterization_state.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	rasterization_state_create_info.cullMode = (PolygonCullMode)p_rasterization_state.cull_mode;
	rasterization_state_create_info.frontFace = (p_rasterization_state.front_face == POLYGON_FRONT_FACE_CLOCKWISE ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
	rasterization_state_create_info.depthBiasEnable = p_rasterization_state.depth_bias_enabled;
	rasterization_state_create_info.depthBiasConstantFactor = p_rasterization_state.depth_bias_constant_factor;
	rasterization_state_create_info.depthBiasClamp = p_rasterization_state.depth_bias_clamp;
	rasterization_state_create_info.depthBiasSlopeFactor = p_rasterization_state.depth_bias_slope_factor;
	rasterization_state_create_info.lineWidth = p_rasterization_state.line_width;

	// Multisample.
	VkPipelineMultisampleStateCreateInfo multisample_state_create_info = {};
	multisample_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample_state_create_info.rasterizationSamples = _ensure_supported_sample_count(p_multisample_state.sample_count);
	multisample_state_create_info.sampleShadingEnable = p_multisample_state.enable_sample_shading;
	multisample_state_create_info.minSampleShading = p_multisample_state.min_sample_shading;
	if (p_multisample_state.sample_mask.size()) {
		static_assert(ARRAYS_COMPATIBLE(uint32_t, VkSampleMask));
		multisample_state_create_info.pSampleMask = p_multisample_state.sample_mask.ptr();
	} else {
		multisample_state_create_info.pSampleMask = nullptr;
	}
	multisample_state_create_info.alphaToCoverageEnable = p_multisample_state.enable_alpha_to_coverage;
	multisample_state_create_info.alphaToOneEnable = p_multisample_state.enable_alpha_to_one;

	// Depth stencil.

	VkPipelineDepthStencilStateCreateInfo depth_stencil_state_create_info = {};
	depth_stencil_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depth_stencil_state_create_info.depthTestEnable = p_depth_stencil_state.enable_depth_test;
	depth_stencil_state_create_info.depthWriteEnable = p_depth_stencil_state.enable_depth_write;
	depth_stencil_state_create_info.depthCompareOp = (VkCompareOp)p_depth_stencil_state.depth_compare_operator;
	depth_stencil_state_create_info.depthBoundsTestEnable = p_depth_stencil_state.enable_depth_range;
	depth_stencil_state_create_info.stencilTestEnable = p_depth_stencil_state.enable_stencil;

	depth_stencil_state_create_info.front.failOp = (VkStencilOp)p_depth_stencil_state.front_op.fail;
	depth_stencil_state_create_info.front.passOp = (VkStencilOp)p_depth_stencil_state.front_op.pass;
	depth_stencil_state_create_info.front.depthFailOp = (VkStencilOp)p_depth_stencil_state.front_op.depth_fail;
	depth_stencil_state_create_info.front.compareOp = (VkCompareOp)p_depth_stencil_state.front_op.compare;
	depth_stencil_state_create_info.front.compareMask = p_depth_stencil_state.front_op.compare_mask;
	depth_stencil_state_create_info.front.writeMask = p_depth_stencil_state.front_op.write_mask;
	depth_stencil_state_create_info.front.reference = p_depth_stencil_state.front_op.reference;

	depth_stencil_state_create_info.back.failOp = (VkStencilOp)p_depth_stencil_state.back_op.fail;
	depth_stencil_state_create_info.back.passOp = (VkStencilOp)p_depth_stencil_state.back_op.pass;
	depth_stencil_state_create_info.back.depthFailOp = (VkStencilOp)p_depth_stencil_state.back_op.depth_fail;
	depth_stencil_state_create_info.back.compareOp = (VkCompareOp)p_depth_stencil_state.back_op.compare;
	depth_stencil_state_create_info.back.compareMask = p_depth_stencil_state.back_op.compare_mask;
	depth_stencil_state_create_info.back.writeMask = p_depth_stencil_state.back_op.write_mask;
	depth_stencil_state_create_info.back.reference = p_depth_stencil_state.back_op.reference;

	depth_stencil_state_create_info.minDepthBounds = p_depth_stencil_state.depth_range_min;
	depth_stencil_state_create_info.maxDepthBounds = p_depth_stencil_state.depth_range_max;

	// Blend state.

	VkPipelineColorBlendStateCreateInfo color_blend_state_create_info = {};
	color_blend_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	color_blend_state_create_info.logicOpEnable = p_blend_state.enable_logic_op;
	color_blend_state_create_info.logicOp = (VkLogicOp)p_blend_state.logic_op;

	VkPipelineColorBlendAttachmentState *vk_attachment_states = ALLOCA_ARRAY(VkPipelineColorBlendAttachmentState, p_color_attachments.size());
	{
		for (uint32_t i = 0; i < p_color_attachments.size(); i++) {
			vk_attachment_states[i] = {};
			if (p_color_attachments[i] != ATTACHMENT_UNUSED) {
				vk_attachment_states[i].blendEnable = p_blend_state.attachments[i].enable_blend;

				vk_attachment_states[i].srcColorBlendFactor = (VkBlendFactor)p_blend_state.attachments[i].src_color_blend_factor;
				vk_attachment_states[i].dstColorBlendFactor = (VkBlendFactor)p_blend_state.attachments[i].dst_color_blend_factor;
				vk_attachment_states[i].colorBlendOp = (VkBlendOp)p_blend_state.attachments[i].color_blend_op;

				vk_attachment_states[i].srcAlphaBlendFactor = (VkBlendFactor)p_blend_state.attachments[i].src_alpha_blend_factor;
				vk_attachment_states[i].dstAlphaBlendFactor = (VkBlendFactor)p_blend_state.attachments[i].dst_alpha_blend_factor;
				vk_attachment_states[i].alphaBlendOp = (VkBlendOp)p_blend_state.attachments[i].alpha_blend_op;

				if (p_blend_state.attachments[i].write_r) {
					vk_attachment_states[i].colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
				}
				if (p_blend_state.attachments[i].write_g) {
					vk_attachment_states[i].colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
				}
				if (p_blend_state.attachments[i].write_b) {
					vk_attachment_states[i].colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
				}
				if (p_blend_state.attachments[i].write_a) {
					vk_attachment_states[i].colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
				}
			}
		}
	}
	color_blend_state_create_info.attachmentCount = p_color_attachments.size();
	color_blend_state_create_info.pAttachments = vk_attachment_states;

	color_blend_state_create_info.blendConstants[0] = p_blend_state.blend_constant.r;
	color_blend_state_create_info.blendConstants[1] = p_blend_state.blend_constant.g;
	color_blend_state_create_info.blendConstants[2] = p_blend_state.blend_constant.b;
	color_blend_state_create_info.blendConstants[3] = p_blend_state.blend_constant.a;

	// Dynamic state.

	VkPipelineDynamicStateCreateInfo dynamic_state_create_info = {};
	dynamic_state_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;

	static const uint32_t MAX_DYN_STATE_COUNT = 9;
	VkDynamicState *vk_dynamic_states = ALLOCA_ARRAY(VkDynamicState, MAX_DYN_STATE_COUNT);
	uint32_t vk_dynamic_states_count = 0;

	vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_VIEWPORT; // Viewport and scissor are always dynamic.
	vk_dynamic_states_count++;
	vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_SCISSOR;
	vk_dynamic_states_count++;
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_LINE_WIDTH)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_LINE_WIDTH;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_DEPTH_BIAS)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_DEPTH_BIAS;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_BLEND_CONSTANTS)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_DEPTH_BOUNDS)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_COMPARE_MASK)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_WRITE_MASK)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
		vk_dynamic_states_count++;
	}
	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_REFERENCE)) {
		vk_dynamic_states[vk_dynamic_states_count] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
		vk_dynamic_states_count++;
	}
	DEV_ASSERT(vk_dynamic_states_count <= MAX_DYN_STATE_COUNT);

	dynamic_state_create_info.dynamicStateCount = vk_dynamic_states_count;
	dynamic_state_create_info.pDynamicStates = vk_dynamic_states;

	void *graphics_pipeline_nextptr = nullptr;

	if (fsr_capabilities.attachment_supported) {
		// Fragment shading rate.
		// If FSR is used, this defines how the different FSR types are combined.
		// combinerOps[0] decides how we use the output of pipeline and primitive (drawcall) FSR.
		// combinerOps[1] decides how we use the output of combinerOps[0] and our attachment FSR.

		VkPipelineFragmentShadingRateStateCreateInfoKHR *fsr_create_info = ALLOCA_SINGLE(VkPipelineFragmentShadingRateStateCreateInfoKHR);
		*fsr_create_info = {};
		fsr_create_info->sType = VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR;
		fsr_create_info->fragmentSize = { 4, 4 };
		fsr_create_info->combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR; // We don't use pipeline/primitive FSR so this really doesn't matter.
		fsr_create_info->combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR; // Always use the outcome of attachment FSR if enabled.

		graphics_pipeline_nextptr = fsr_create_info;
	}

	// Finally, pipeline create info.

	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	QA_PIPELINE_SCOPE(qa_driver, "driver/graphics/%.82s", shader_info->name.utf8().get_data());

	VkGraphicsPipelineCreateInfo pipeline_create_info = {};

	pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeline_create_info.pNext = graphics_pipeline_nextptr;
	pipeline_create_info.stageCount = shader_info->vk_stages_create_info.size();

	ERR_FAIL_COND_V_MSG(pipeline_create_info.stageCount == 0, PipelineID(),
			"Can't create Vulkan pipeline without shader module. Make sure shader modules are destroyed only after all associated pipelines are created.");
	VkPipelineShaderStageCreateInfo *vk_pipeline_stages = ALLOCA_ARRAY(VkPipelineShaderStageCreateInfo, shader_info->vk_stages_create_info.size());

	thread_local std::vector<uint8_t> respv_optimized_data;
	thread_local LocalVector<respv::SpecConstant> respv_spec_constants;
	thread_local LocalVector<VkShaderModule> respv_shader_modules;
	thread_local LocalVector<VkSpecializationMapEntry> specialization_entries;

#if RECORD_PIPELINE_STATISTICS
	thread_local LocalVector<uint64_t> respv_run_time;
	thread_local LocalVector<uint64_t> respv_size;
	uint32_t stage_count = shader_info->vk_stages_create_info.size();
	respv_run_time.clear();
	respv_size.clear();
	respv_run_time.resize_initialized(stage_count);
	respv_size.resize_initialized(stage_count);
#endif

	respv_shader_modules.clear();
	specialization_entries.clear();

	for (uint32_t i = 0; i < shader_info->vk_stages_create_info.size(); i++) {
		vk_pipeline_stages[i] = shader_info->vk_stages_create_info[i];

		if (p_specialization_constants.size()) {
			bool use_pipeline_spec_constants = true;
			bool respv_attempted = false;
			bool respv_succeeded = false;
#if RECORD_PIPELINE_STATISTICS
			uint64_t respv_start_time = 0;
#endif
			{
#ifdef ANDROID_ENABLED
				std::shared_lock<std::shared_mutex> respv_lock(respv_shaders_mutex);
#endif
				if ((i < shader_info->respv_stage_shaders.size()) && !shader_info->respv_stage_shaders[i].empty()) {
					respv_attempted = true;
#if RECORD_PIPELINE_STATISTICS
					respv_start_time = OS::get_singleton()->get_ticks_usec();
#endif
					// Attempt to optimize the shader using re-spirv before relying on the driver.
					respv_spec_constants.resize(p_specialization_constants.size());
					for (uint32_t j = 0; j < p_specialization_constants.size(); j++) {
						respv_spec_constants[j].specId = p_specialization_constants[j].constant_id;
						respv_spec_constants[j].values.resize(1);
						respv_spec_constants[j].values[0] = p_specialization_constants[j].int_value;
					}

					respv::Options respv_options;
#if RESPV_DONT_REMOVE_DEAD_CODE
					respv_options.removeDeadCode = false;
#endif
					// Inlining PCSS, local fog, or ubershader branches can make a specialized module
					// larger than the Adreno 730 compiler accepts. Keep the compact module and
					// Vulkan specialization constants when inlining exceeds its budget.
					if (respv::Optimizer::run(shader_info->respv_stage_shaders[i], respv_spec_constants.ptr(), respv_spec_constants.size(), respv_optimized_data, respv_options) &&
							(respv_optimized_data.size() < 255 * 1024 ||
									(!shader_info->name.begins_with("TileLightingPassShaderRD:") &&
											physical_device_properties.vendorID != RenderingContextDriver::Vendor::VENDOR_QUALCOMM))) {
						respv_succeeded = true;
#if RESPV_VERBOSE
						String spec_constants;
						for (uint32_t j = 0; j < p_specialization_constants.size(); j++) {
							spec_constants += vformat("%d: %d", p_specialization_constants[j].constant_id, p_specialization_constants[j].int_value);
							if (j < p_specialization_constants.size() - 1) {
								spec_constants += ", ";
							}
						}

						print_line(vformat("re-spirv transformed the shader from %d bytes to %d bytes with constants %s (%d).", shader_info->respv_stage_shaders[i].inlinedSpirvWords.size() * sizeof(uint32_t), respv_optimized_data.size(), spec_constants, p_shader.id));
#endif
					}
				}
			}

			if (respv_succeeded) {
				// Create the shader module with the optimized output.
				VkShaderModule shader_module = VK_NULL_HANDLE;
				VkShaderModuleCreateInfo shader_module_create_info = {};
				shader_module_create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
				shader_module_create_info.pCode = (const uint32_t *)(respv_optimized_data.data());
				shader_module_create_info.codeSize = respv_optimized_data.size();

				POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_LOCK
				VkResult err = vkCreateShaderModule(vk_device, &shader_module_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE), &shader_module);
				POWERVR_ROGUE_SHADER_CRASH_WORKAROUND_MUTEX_UNLOCK

				if (err == VK_SUCCESS) {
					// Replace the module used in the creation info.
					vk_pipeline_stages[i].module = shader_module;
					respv_shader_modules.push_back(shader_module);
					use_pipeline_spec_constants = false;
				}

#if RECORD_PIPELINE_STATISTICS
				respv_run_time[i] = OS::get_singleton()->get_ticks_usec() - respv_start_time;
				respv_size[i] = respv_optimized_data.size();
#endif
			} else if (respv_attempted) {
#if RESPV_VERBOSE
				print_line("re-spirv failed to optimize the shader.");
#endif
			}

			if (use_pipeline_spec_constants) {
				// Use specialization constants through the driver.
				if (specialization_entries.is_empty()) {
					specialization_entries.resize(p_specialization_constants.size());
					for (uint32_t j = 0; j < p_specialization_constants.size(); j++) {
						specialization_entries[j] = {};
						specialization_entries[j].constantID = p_specialization_constants[j].constant_id;
						specialization_entries[j].offset = (const char *)&p_specialization_constants[j].int_value - (const char *)p_specialization_constants.ptr();
						specialization_entries[j].size = sizeof(uint32_t);
					}
				}

				VkSpecializationInfo *specialization_info = ALLOCA_SINGLE(VkSpecializationInfo);
				*specialization_info = {};
				specialization_info->dataSize = p_specialization_constants.size() * sizeof(PipelineSpecializationConstant);
				specialization_info->pData = p_specialization_constants.ptr();
				specialization_info->mapEntryCount = specialization_entries.size();
				specialization_info->pMapEntries = specialization_entries.ptr();

				vk_pipeline_stages[i].pSpecializationInfo = specialization_info;
			}
		}
	}

	const RenderPassInfo *render_pass = (const RenderPassInfo *)(p_render_pass.id);
	pipeline_create_info.pStages = vk_pipeline_stages;
	pipeline_create_info.pVertexInputState = vertex_input_state_create_info;
	pipeline_create_info.pInputAssemblyState = &input_assembly_create_info;
	pipeline_create_info.pTessellationState = &tessellation_create_info;
	pipeline_create_info.pViewportState = &viewport_state_create_info;
	pipeline_create_info.pRasterizationState = &rasterization_state_create_info;
	pipeline_create_info.pMultisampleState = &multisample_state_create_info;
	pipeline_create_info.pDepthStencilState = &depth_stencil_state_create_info;
	pipeline_create_info.pColorBlendState = &color_blend_state_create_info;
	pipeline_create_info.pDynamicState = &dynamic_state_create_info;
	pipeline_create_info.layout = shader_info->vk_pipeline_layout;
	pipeline_create_info.renderPass = render_pass->vk_render_pass;
	pipeline_create_info.subpass = p_render_subpass;

#if RECORD_PIPELINE_STATISTICS
	uint64_t pipeline_start_time = OS::get_singleton()->get_ticks_usec();
#endif

	VkPipeline vk_pipeline = VK_NULL_HANDLE;
	VkResult err = VK_ERROR_UNKNOWN;
	bool warm_cache_hit = false;
	{
		VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
		VkPipelineCache vk_cache = cache_guard.vk_cache;
		const bool lock_vendor = serialize_pipeline_compiles;
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.lock();
		}
		if (pipeline_cache_control_support) {
			VkGraphicsPipelineCreateInfo probe_ci = pipeline_create_info;
			probe_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
			QA_PIPELINE_SCOPE(qa_probe, "vk/probeGraphics/%.78s", shader_info->name.utf8().get_data());
			VkResult probe_err = vkCreateGraphicsPipelines(vk_device, vk_cache, 1, &probe_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &vk_pipeline);
			if (probe_err == VK_SUCCESS && vk_pipeline != VK_NULL_HANDLE) {
				err = VK_SUCCESS;
				warm_cache_hit = true;
				pipeline_cache_hits.fetch_add(1u, std::memory_order_relaxed);
			} else {
				vk_pipeline = VK_NULL_HANDLE;
			}
		}
#ifdef ANDROID_ENABLED
		uint64_t compile_elapsed_usec = 0u;
#endif
		if (!warm_cache_hit) {
			pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
			active_pipeline_compiles.fetch_add(1u, std::memory_order_acq_rel);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t0 = _android_pipeline_ticks_usec();
#endif
			QA_PIPELINE_SCOPE(qa_create, "vk/createGraphics/%.78s", shader_info->name.utf8().get_data());
			err = vkCreateGraphicsPipelines(vk_device, vk_cache, 1, &pipeline_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &vk_pipeline);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t1 = _android_pipeline_ticks_usec();
			compile_elapsed_usec = compile_t1 >= compile_t0 ? (compile_t1 - compile_t0) : 0u;
#endif
			active_pipeline_compiles.fetch_sub(1u, std::memory_order_acq_rel);
		}
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.unlock();
		}
#ifdef ANDROID_ENABLED
		if (!warm_cache_hit) {
			_android_maybe_purge_vendor_compiler_heap(compile_elapsed_usec);
		}
#endif
	}

	// Don't print error for VK_ERROR_UNKNOWN on Adreno 660.
	if (unlikely(err == VK_ERROR_UNKNOWN && driver_workarounds.dont_print_on_render_pipeline_creation_failure)) {
		return PipelineID();
	}

	ERR_FAIL_COND_V_MSG(err, PipelineID(), vformat("Couldn't create Vulkan graphics pipelines (VkResult error %d) for shader '%s'.", err, shader_info->name));

	if (pipeline_cache_control_support && !warm_cache_hit) {
		prewarm_dirty_pipelines.fetch_add(1u, std::memory_order_release);
	}

#if RECORD_PIPELINE_STATISTICS
	{
		MutexLock lock(pipeline_statistics.file_access_mutex);
		uint64_t pipeline_creation_time = OS::get_singleton()->get_ticks_usec() - pipeline_start_time;
		for (uint32_t i = 0; i < shader_info->vk_stages_create_info.size(); i++) {
			PackedStringArray csv_array = {
				shader_info->name,
				String::num_uint64(hash_murmur3_buffer(shader_info->spirv_stage_bytes[i].ptr(), shader_info->spirv_stage_bytes[i].size())),
				String::num_uint64(i),
				String::num_uint64(respv_size[i] > 0),
				String::num_uint64(shader_info->original_stage_size[i]),
				String::num_uint64(respv_size[i] > 0 ? respv_size[i] : shader_info->spirv_stage_bytes[i].size()),
				String::num_uint64(respv_run_time[i] + pipeline_creation_time)
			};

			pipeline_statistics.file_access->store_csv_line(csv_array);
		}

		pipeline_statistics.file_access->flush();
	}
#endif

	// Destroy any modules created temporarily by re-spirv.
	for (VkShaderModule vk_module : respv_shader_modules) {
		vkDestroyShaderModule(vk_device, vk_module, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_SHADER_MODULE));
	}

	return PipelineID(vk_pipeline);
}

/********************/
/**** RAYTRACING ****/
/********************/

// RDD::AccelerationStructureFlagBits == VkBuildAccelerationStructureFlagBitsKHR.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT, VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT, VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT, VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT, VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_LOW_MEMORY_BIT, VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR));

// RDD::AccelerationStructureGeometryBits == VkGeometryFlagsKHR.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT, VK_GEOMETRY_OPAQUE_BIT_KHR));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT, VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR));

bool RenderingDeviceDriverVulkan::blas_format_supported(DataFormat p_format) const {
	VkFormatProperties properties = {};
	vkGetPhysicalDeviceFormatProperties(physical_device, RD_TO_VK_FORMAT[p_format], &properties);
	return (properties.bufferFeatures & VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) != 0;
}

RDD::AccelerationStructureID RenderingDeviceDriverVulkan::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	ERR_FAIL_COND_V(p_geometries.size() > 0 && !p_geometries.ptr(), AccelerationStructureID());
	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		ERR_FAIL_INDEX_V(p_geometries[i].vertex_format, DATA_FORMAT_MAX, AccelerationStructureID());
	}

#if VULKAN_RAYTRACING_ENABLED
	AccelerationStructureInfo *accel_info = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);

	accel_info->geometries.resize(p_geometries.size());
	accel_info->range_infos.resize(p_geometries.size());

	thread_local LocalVector<uint32_t> max_primitive_counts;
	max_primitive_counts.resize(p_geometries.size());

	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		const AccelerationStructureGeometry &geometry = p_geometries[i];

		VkAccelerationStructureGeometryKHR &vk_geometry = accel_info->geometries[i];
		vk_geometry = {};
		vk_geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		vk_geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
		vk_geometry.flags = geometry.flags;

		vk_geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		vk_geometry.geometry.triangles.vertexFormat = RD_TO_VK_FORMAT[geometry.vertex_format];
		vk_geometry.geometry.triangles.vertexData.deviceAddress = buffer_get_device_address(geometry.vertex_buffer) + geometry.vertex_offset;
		vk_geometry.geometry.triangles.vertexStride = geometry.vertex_stride;
		// Number of vertices in vertexData minus one, aka max vertex index.
		vk_geometry.geometry.triangles.maxVertex = (geometry.vertex_count ? (geometry.vertex_count - 1) : 0);

		// Info for building BLAS.
		uint32_t primitive_count;
		if (geometry.index_buffer != BufferID()) {
			vk_geometry.geometry.triangles.indexType = (geometry.index_format == INDEX_BUFFER_FORMAT_UINT16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
			vk_geometry.geometry.triangles.indexData.deviceAddress = buffer_get_device_address(geometry.index_buffer) + geometry.index_offset;
			primitive_count = geometry.index_count / 3;
		} else {
			vk_geometry.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
			primitive_count = geometry.vertex_count / 3;
		}

		VkAccelerationStructureBuildRangeInfoKHR &vk_range_info = accel_info->range_infos[i];
		vk_range_info = {};
		vk_range_info.primitiveCount = primitive_count;

		max_primitive_counts[i] = primitive_count;
	}

	accel_info->build_info = {};
	accel_info->build_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	accel_info->build_info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	accel_info->build_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	accel_info->build_info.pGeometries = accel_info->geometries.ptr();
	accel_info->build_info.geometryCount = p_geometries.size();
	accel_info->build_info.flags = p_flags;

	VkAccelerationStructureBuildSizesInfoKHR size_info = {};
	size_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

	device_functions.GetAccelerationStructureBuildSizesKHR(vk_device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &accel_info->build_info, max_primitive_counts.ptr(), &size_info);
	if (!_acceleration_structure_create(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, size_info, accel_info)) {
		acceleration_structure_free(AccelerationStructureID(accel_info));
		return AccelerationStructureID();
	}
	VkAccelerationStructureDeviceAddressInfoKHR address_info = {};
	address_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	address_info.accelerationStructure = accel_info->vk_acceleration_structure;
	accel_info->device_address = device_functions.GetAccelerationStructureDeviceAddressKHR(vk_device, &address_info);

	return AccelerationStructureID(accel_info);
#else
	return AccelerationStructureID();
#endif
}

#if VULKAN_RAYTRACING_ENABLED
static _FORCE_INLINE_ void _store_transform_transposed_3x4(const Transform3D &p_mtx, VkTransformMatrixKHR &r_mtx) {
	r_mtx.matrix[0][0] = p_mtx.basis.rows[0][0];
	r_mtx.matrix[0][1] = p_mtx.basis.rows[0][1];
	r_mtx.matrix[0][2] = p_mtx.basis.rows[0][2];
	r_mtx.matrix[0][3] = p_mtx.origin.x;
	r_mtx.matrix[1][0] = p_mtx.basis.rows[1][0];
	r_mtx.matrix[1][1] = p_mtx.basis.rows[1][1];
	r_mtx.matrix[1][2] = p_mtx.basis.rows[1][2];
	r_mtx.matrix[1][3] = p_mtx.origin.y;
	r_mtx.matrix[2][0] = p_mtx.basis.rows[2][0];
	r_mtx.matrix[2][1] = p_mtx.basis.rows[2][1];
	r_mtx.matrix[2][2] = p_mtx.basis.rows[2][2];
	r_mtx.matrix[2][3] = p_mtx.origin.z;
}
#endif

RDD::AccelerationStructureID RenderingDeviceDriverVulkan::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
#if VULKAN_RAYTRACING_ENABLED
	AccelerationStructureInfo *accel_info = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);

	accel_info->geometries.resize_initialized(1);
	accel_info->geometries[0].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	accel_info->geometries[0].geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	accel_info->geometries[0].geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;

	accel_info->build_info = {};
	accel_info->build_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	accel_info->build_info.flags = p_flags;
	accel_info->build_info.geometryCount = 1;
	accel_info->build_info.pGeometries = &accel_info->geometries[0];
	accel_info->build_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	accel_info->build_info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

	VkAccelerationStructureBuildSizesInfoKHR size_info = {};
	size_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	device_functions.GetAccelerationStructureBuildSizesKHR(vk_device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &accel_info->build_info, &p_max_instance_count, &size_info);

	accel_info->range_infos.resize_initialized(1);

	if (!_acceleration_structure_create(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, size_info, accel_info)) {
		acceleration_structure_free(AccelerationStructureID(accel_info));
		return AccelerationStructureID();
	}
	return AccelerationStructureID(accel_info);
#else
	return AccelerationStructureID();
#endif
}

void RenderingDeviceDriverVulkan::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
#if VULKAN_RAYTRACING_ENABLED
	VkAccelerationStructureInstanceKHR *vk_instance = (VkAccelerationStructureInstanceKHR *)r_driver_instance;
	_store_transform_transposed_3x4(p_instance.transform, vk_instance->transform);
	vk_instance->instanceCustomIndex = p_instance.id;
	vk_instance->mask = p_instance.mask;
	vk_instance->instanceShaderBindingTableRecordOffset = p_instance.hit_sbt_offset;
	vk_instance->flags = p_instance.flags;

	if (p_instance.blas) {
		const AccelerationStructureInfo *blas_info = (const AccelerationStructureInfo *)p_instance.blas.id;
		vk_instance->accelerationStructureReference = blas_info->device_address;
	} else {
		vk_instance->accelerationStructureReference = 0;
	}
#endif
}

#if VULKAN_RAYTRACING_ENABLED
static VkDeviceAddress _align_up_address(VkDeviceAddress address, VkDeviceAddress alignment) {
	return (address + (alignment - 1)) & ~(alignment - 1);
}
#endif

bool RenderingDeviceDriverVulkan::_acceleration_structure_create(VkAccelerationStructureTypeKHR p_type, VkAccelerationStructureBuildSizesInfoKHR p_size_info, AccelerationStructureInfo *r_accel_info) {
#if VULKAN_RAYTRACING_ENABLED
	RDD::BufferID buffer = buffer_create(p_size_info.accelerationStructureSize, RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT | RDD::BUFFER_USAGE_STORAGE_BIT | RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU, UINT64_MAX);
	r_accel_info->buffer = buffer;
	if (!buffer) {
		return false;
	}

	// Scratch address must be a multiple of minAccelerationStructureScratchOffsetAlignment.
	r_accel_info->scratch_alignment = acceleration_structure_capabilities.min_acceleration_structure_scratch_offset_alignment;
	r_accel_info->scratch_size = p_size_info.buildScratchSize + r_accel_info->scratch_alignment;

	VkAccelerationStructureCreateInfoKHR accel_create_info = {};
	accel_create_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	accel_create_info.type = p_type;
	accel_create_info.size = p_size_info.accelerationStructureSize;
	accel_create_info.buffer = ((const BufferInfo *)buffer.id)->vk_buffer;
	VkResult err = device_functions.CreateAccelerationStructureKHR(vk_device, &accel_create_info, nullptr, &r_accel_info->vk_acceleration_structure);
	if (err != VK_SUCCESS) {
		r_accel_info->vk_acceleration_structure = VK_NULL_HANDLE;
		ERR_FAIL_V_MSG(false, vformat("Couldn't create Vulkan raytracing acceleration structure (VkResult error %d).", err));
	}
	r_accel_info->build_info.dstAccelerationStructure = r_accel_info->vk_acceleration_structure;
	return true;
#else
	return false;
#endif
}

void RenderingDeviceDriverVulkan::acceleration_structure_free(AccelerationStructureID p_acceleration_structure) {
#if VULKAN_RAYTRACING_ENABLED
	AccelerationStructureInfo *accel_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL_MSG(accel_info, "Vulkan raytracing acceleration structure input parameter is not valid.");
	if (accel_info->vk_acceleration_structure) {
		device_functions.DestroyAccelerationStructureKHR(vk_device, accel_info->vk_acceleration_structure, nullptr);
	}
	if (accel_info->buffer) {
		buffer_free(accel_info->buffer);
	}
	VersatileResource::free(resources_allocator, accel_info);
#endif
}

uint32_t RenderingDeviceDriverVulkan::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) {
	AccelerationStructureInfo *accel_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL_V_MSG(accel_info, 0, "Vulkan raytracing acceleration structure input parameter is not valid.");
	return accel_info->scratch_size;
}

VkStridedDeviceAddressRegionKHR RenderingDeviceDriverVulkan::_sbt_to_vk_strided_device_address_region(const ShaderBindingTable &p_sbt) {
	VkStridedDeviceAddressRegionKHR vk_strided_device_address_region = {};
	if (p_sbt.buffer) {
		vk_strided_device_address_region.deviceAddress = buffer_get_device_address(p_sbt.buffer) + p_sbt.offset;
		vk_strided_device_address_region.stride = p_sbt.stride;
		vk_strided_device_address_region.size = p_sbt.size;

		DEV_ASSERT((vk_strided_device_address_region.deviceAddress & (raytracing_capabilities.shader_group_base_alignment - 1)) == 0 && "Shader binding table address must be aligned to API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT.");
		DEV_ASSERT((vk_strided_device_address_region.stride & (raytracing_capabilities.shader_group_handle_alignment - 1)) == 0 && "Shader binding table stride must be aligned to API_TRAIT_SHADER_GROUP_HANDLE_ALIGNMENT.");
	}
	return vk_strided_device_address_region;
}

// ----- COMMANDS -----

void RenderingDeviceDriverVulkan::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) {
#if VULKAN_RAYTRACING_ENABLED
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	AccelerationStructureInfo *accel_info = (AccelerationStructureInfo *)p_acceleration_structure.id;

	VkAccelerationStructureBuildGeometryInfoKHR *build_info = &accel_info->build_info;
	VkDeviceAddress scratch_address = buffer_get_device_address(p_scratch_buffer);
	build_info->scratchData.deviceAddress = _align_up_address(scratch_address, accel_info->scratch_alignment);

	const VkAccelerationStructureBuildRangeInfoKHR *range_infos = accel_info->range_infos.ptr();

	device_functions.CmdBuildAccelerationStructuresKHR(command_buffer->vk_command_buffer, 1, build_info, &range_infos);
#endif
}

void RenderingDeviceDriverVulkan::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) {
#if VULKAN_RAYTRACING_ENABLED
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	AccelerationStructureInfo *accel_info = (AccelerationStructureInfo *)p_acceleration_structure.id;

	accel_info->geometries[0].geometry.instances.data.deviceAddress = buffer_get_device_address(p_instance_buffer) + p_instance_offset;
	accel_info->range_infos[0].primitiveCount = p_instance_count;

	VkAccelerationStructureBuildGeometryInfoKHR *build_info = &accel_info->build_info;
	VkDeviceAddress scratch_address = buffer_get_device_address(p_scratch_buffer);
	build_info->scratchData.deviceAddress = _align_up_address(scratch_address, accel_info->scratch_alignment);

	const VkAccelerationStructureBuildRangeInfoKHR *range_infos = accel_info->range_infos.ptr();

	device_functions.CmdBuildAccelerationStructuresKHR(command_buffer->vk_command_buffer, 1, build_info, &range_infos);
#endif
}

void RenderingDeviceDriverVulkan::command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, (VkPipeline)p_pipeline.id);
}

void RenderingDeviceDriverVulkan::command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_set.id;
	vkCmdBindDescriptorSets(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, shader_info->vk_pipeline_layout, p_set_index, 1, &usi->vk_descriptor_set, 0, nullptr);
}

void RenderingDeviceDriverVulkan::command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
#if VULKAN_RAYTRACING_ENABLED
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	VkStridedDeviceAddressRegionKHR raygen_sbt = _sbt_to_vk_strided_device_address_region(p_raygen_sbt);
	VkStridedDeviceAddressRegionKHR miss_sbt = _sbt_to_vk_strided_device_address_region(p_miss_sbt);
	VkStridedDeviceAddressRegionKHR hit_sbt = _sbt_to_vk_strided_device_address_region(p_hit_sbt);
	VkStridedDeviceAddressRegionKHR callable_sbt = {};
	device_functions.CmdTraceRaysKHR(command_buffer->vk_command_buffer, &raygen_sbt, &miss_sbt, &hit_sbt, &callable_sbt, p_width, p_height, p_depth);
#endif
}

// --- PIPELINE ---

RDD::RaytracingPipelineID RenderingDeviceDriverVulkan::raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) {
#if VULKAN_RAYTRACING_ENABLED
	VkPipelineShaderStageCreateInfo *stages = ALLOCA_ARRAY(VkPipelineShaderStageCreateInfo, p_shaders.size());

	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		const PipelineShader &shader = p_shaders[i];
		const ShaderInfo *shader_info = (const ShaderInfo *)shader.shader.id;
		bool found_shader_stage = false;

		for (uint32_t j = 0; j < shader_info->vk_stages_create_info.size(); j++) {
			const VkPipelineShaderStageCreateInfo &create_info = shader_info->vk_stages_create_info[j];
			if (create_info.stage & RD_STAGE_TO_VK_SHADER_STAGE_BITS[shader.shader_stage]) {
				stages[i] = create_info;

				if (shader.specialization_constants.size()) {
					VkSpecializationMapEntry *specialization_map_entries = ALLOCA_ARRAY(VkSpecializationMapEntry, shader.specialization_constants.size());
					for (uint32_t k = 0; k < shader.specialization_constants.size(); k++) {
						specialization_map_entries[k] = {};
						specialization_map_entries[k].constantID = shader.specialization_constants[k].constant_id;
						specialization_map_entries[k].offset = (const char *)&shader.specialization_constants[k].int_value - (const char *)shader.specialization_constants.ptr();
						specialization_map_entries[k].size = sizeof(uint32_t);
					}

					VkSpecializationInfo *specialization_info = ALLOCA_SINGLE(VkSpecializationInfo);
					specialization_info->dataSize = shader.specialization_constants.size() * sizeof(PipelineSpecializationConstant);
					specialization_info->pData = shader.specialization_constants.ptr();
					specialization_info->mapEntryCount = shader.specialization_constants.size();
					specialization_info->pMapEntries = specialization_map_entries;

					stages[i].pSpecializationInfo = specialization_info;
				}

				found_shader_stage = true;
				break;
			}
		}

		ERR_FAIL_COND_V_MSG(!found_shader_stage, RaytracingPipelineID(), vformat("Shader \"%s\" doesn't have a stage compatible with the specified raytracing PipelineShaderStage.", shader_info->name));
	}

	uint32_t shader_group_count = p_raygen_shader_indices.size() + p_miss_shader_indices.size() + p_hit_groups.size();
	VkRayTracingShaderGroupCreateInfoKHR *shader_groups = ALLOCA_ARRAY(VkRayTracingShaderGroupCreateInfoKHR, shader_group_count);

	for (uint32_t i = 0; i < p_raygen_shader_indices.size(); i++) {
		VkRayTracingShaderGroupCreateInfoKHR &vk_shader_group = shader_groups[i];
		vk_shader_group = {};
		vk_shader_group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		vk_shader_group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
		vk_shader_group.generalShader = p_raygen_shader_indices[i];
		vk_shader_group.closestHitShader = VK_SHADER_UNUSED_KHR;
		vk_shader_group.anyHitShader = VK_SHADER_UNUSED_KHR;
		vk_shader_group.intersectionShader = VK_SHADER_UNUSED_KHR;
	}

	for (uint32_t i = 0; i < p_miss_shader_indices.size(); i++) {
		VkRayTracingShaderGroupCreateInfoKHR &vk_shader_group = shader_groups[p_raygen_shader_indices.size() + i];
		vk_shader_group = {};
		vk_shader_group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		vk_shader_group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
		vk_shader_group.generalShader = p_miss_shader_indices[i];
		vk_shader_group.closestHitShader = VK_SHADER_UNUSED_KHR;
		vk_shader_group.anyHitShader = VK_SHADER_UNUSED_KHR;
		vk_shader_group.intersectionShader = VK_SHADER_UNUSED_KHR;
	}

	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		const HitGroup &hit_group = p_hit_groups[i];

		VkRayTracingShaderGroupCreateInfoKHR &vk_shader_group = shader_groups[p_raygen_shader_indices.size() + p_miss_shader_indices.size() + i];
		vk_shader_group = {};
		vk_shader_group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		vk_shader_group.type = hit_group.intersection_shader_index != UINT32_MAX ? VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR : VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
		vk_shader_group.generalShader = VK_SHADER_UNUSED_KHR;
		vk_shader_group.closestHitShader = hit_group.closest_hit_shader_index;
		vk_shader_group.anyHitShader = hit_group.any_hit_shader_index;
		vk_shader_group.intersectionShader = hit_group.intersection_shader_index;
	}

	const ShaderInfo *layout_defining_shader_info = (const ShaderInfo *)p_layout_defining_shader.id;

	VkRayTracingPipelineCreateInfoKHR pipeline_create_info = {};
	pipeline_create_info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
	pipeline_create_info.layout = layout_defining_shader_info->vk_pipeline_layout;
	pipeline_create_info.stageCount = p_shaders.size();
	pipeline_create_info.pStages = stages;
	pipeline_create_info.groupCount = shader_group_count;
	pipeline_create_info.pGroups = shader_groups;
	pipeline_create_info.maxPipelineRayRecursionDepth = p_max_trace_recursion_depth;

	VkPipeline vk_pipeline = VK_NULL_HANDLE;
	VkResult err = VK_ERROR_UNKNOWN;
	{
		VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
		err = device_functions.CreateRaytracingPipelinesKHR(vk_device, VK_NULL_HANDLE, cache_guard.vk_cache, 1, &pipeline_create_info, nullptr, &vk_pipeline);
	}
	ERR_FAIL_COND_V_MSG(err, RaytracingPipelineID(), vformat("Couldn't create Vulkan raytracing pipelines (VkResult error %d).", err));

	return RaytracingPipelineID(vk_pipeline);
#else
	return RaytracingPipelineID();
#endif
}

void RenderingDeviceDriverVulkan::raytracing_pipeline_free(RaytracingPipelineID p_pipeline) {
#if VULKAN_RAYTRACING_ENABLED
	vkDestroyPipeline(vk_device, (VkPipeline)p_pipeline.id, nullptr);
#endif
}

bool RenderingDeviceDriverVulkan::raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) {
#if VULKAN_RAYTRACING_ENABLED
	ERR_FAIL_COND_V_MSG(
			p_data_stride_bytes < raytracing_capabilities.shader_group_handle_size,
			false,
			vformat("Data stride (%d) must be greater than or equal to the size of the shader group handles (%d).", p_data_stride_bytes, raytracing_capabilities.shader_group_handle_size));

	for (uint32_t i = 0; i < p_group_indices.size(); i++) {
		VkResult err = device_functions.GetRayTracingShaderGroupHandlesKHR(vk_device, (VkPipeline)p_pipeline.id, p_group_index_offset + p_group_indices[i], 1, raytracing_capabilities.shader_group_handle_size, r_data);
		ERR_FAIL_COND_V_MSG(err != VK_SUCCESS, false, vformat("Couldn't get Vulkan raytracing shader group handles (VkResult error %d).", err));
		r_data += p_data_stride_bytes;
	}
	return true;
#else
	return false;
#endif
}

/*****************/
/**** COMPUTE ****/
/*****************/

// ----- COMMANDS -----

void RenderingDeviceDriverVulkan::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	const VkPipeline vk_pipeline = (VkPipeline)p_pipeline.id;
	if (command_buffer->bound_compute_pipeline == vk_pipeline) {
		return;
	}
	command_buffer->bound_compute_pipeline = vk_pipeline;
	vkCmdBindPipeline(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, vk_pipeline);
}

void RenderingDeviceDriverVulkan::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	ERR_FAIL_COND(p_set_count > 0 && (!p_uniform_sets.ptr() || p_uniform_sets.size() < p_set_count));
	if (p_set_count == 0) {
		return;
	}

	VkDescriptorSet stack_sets[16];
	LocalVector<VkDescriptorSet> heap_sets;
	VkDescriptorSet *sets = stack_sets;
	if (unlikely(p_set_count > 16u)) {
		heap_sets.resize(p_set_count);
		sets = heap_sets.ptr();
	}

	uint32_t dynamic_offsets[MAX_DYNAMIC_BUFFERS];
	uint32_t shift = 0u;
	uint32_t curr_dynamic_offset = 0u;

	for (uint32_t i = 0; i < p_set_count; i++) {
		const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[i].id;

		sets[i] = usi->vk_descriptor_set;

		// At this point this assert should already have been validated.
		DEV_ASSERT(curr_dynamic_offset + usi->dynamic_buffers.size() <= MAX_DYNAMIC_BUFFERS);

		const uint32_t dynamic_offset_count = usi->dynamic_buffers.size();
		for (uint32_t j = 0u; j < dynamic_offset_count; ++j) {
			const uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xFu;
			shift += 4u;
			dynamic_offsets[curr_dynamic_offset++] = uint32_t(frame_idx * usi->dynamic_buffers[j]->size);
		}
	}

	CommandBufferInfo *command_buffer = (CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	const VkPipelineLayout vk_layout = shader_info->vk_pipeline_layout;
	const uint32_t new_dsl_count = shader_info->vk_descriptor_set_layouts.size();
	const uint64_t new_pc_hash = (shader_info->push_constant_size > 0u)
			? ((uint64_t(shader_info->vk_push_constant_stages) << 32) | uint64_t(shader_info->push_constant_size))
			: 0ull;

	// Vulkan §14.2.2 pipeline layout compatibility prefix: push constant ranges must match
	// and descriptor set layouts 0..k-1 must be identical (canonical pooled handles).
	const bool same_layout = (vk_layout != VK_NULL_HANDLE && command_buffer->bound_compute_layout == vk_layout);
	uint32_t compat_prefix = 0u;
	if (likely(same_layout)) {
		compat_prefix = MIN(new_dsl_count, CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS);
	} else if (command_buffer->bound_compute_layout != VK_NULL_HANDLE && command_buffer->bound_compute_pc_hash == new_pc_hash) {
		const uint32_t max_check = MIN(command_buffer->bound_compute_dsl_count, MIN(new_dsl_count, CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS));
		while (compat_prefix < max_check &&
				command_buffer->bound_compute_dsl[compat_prefix] == shader_info->vk_descriptor_set_layouts[compat_prefix]) {
			++compat_prefix;
		}
	}

	const bool can_track = (p_first_set_index + p_set_count) <= CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS;
	uint32_t skip = 0u;
	uint32_t bind_end = p_set_count;
	if (can_track && curr_dynamic_offset == 0u && compat_prefix > p_first_set_index) {
		while (skip < p_set_count) {
			const uint32_t slot = p_first_set_index + skip;
			if (slot >= compat_prefix || command_buffer->bound_compute_sets[slot] != sets[skip] || command_buffer->bound_compute_set_has_dynamic[slot]) {
				break;
			}
			++skip;
		}
		if (likely(same_layout)) {
			while (bind_end > skip) {
				const uint32_t idx = bind_end - 1u;
				const uint32_t slot = p_first_set_index + idx;
				if (slot >= compat_prefix || command_buffer->bound_compute_sets[slot] != sets[idx] || command_buffer->bound_compute_set_has_dynamic[slot]) {
					break;
				}
				--bind_end;
			}
		}
	}

	if (unlikely(!same_layout)) {
		// Always update tracked pipeline layout & invalidate sets at or above compat_prefix
		// BEFORE any early return, per Vulkan §14.2.2 pipeline layout compatibility rules.
		for (uint32_t s = compat_prefix; s < CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS; ++s) {
			command_buffer->bound_compute_sets[s] = VK_NULL_HANDLE;
			command_buffer->bound_compute_set_has_dynamic[s] = false;
		}
		command_buffer->bound_compute_layout = vk_layout;
		command_buffer->bound_compute_pc_hash = new_pc_hash;
		const uint32_t tracked_dsl_count = MIN(new_dsl_count, CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS);
		command_buffer->bound_compute_dsl_count = tracked_dsl_count;
		for (uint32_t s = 0; s < tracked_dsl_count; ++s) {
			command_buffer->bound_compute_dsl[s] = shader_info->vk_descriptor_set_layouts[s];
		}
		for (uint32_t s = tracked_dsl_count; s < CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS; ++s) {
			command_buffer->bound_compute_dsl[s] = VK_NULL_HANDLE;
		}
	}

	if (skip == p_set_count) {
		return;
	}

	const uint32_t bind_first = p_first_set_index + skip;
	const uint32_t bind_count = bind_end - skip;
	for (uint32_t i = 0; i < bind_count; ++i) {
		const uint32_t slot = bind_first + i;
		if (slot < CommandBufferInfo::MAX_TRACKED_COMPUTE_SETS) {
			const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[skip + i].id;
			command_buffer->bound_compute_sets[slot] = sets[skip + i];
			command_buffer->bound_compute_set_has_dynamic[slot] = !usi->dynamic_buffers.is_empty();
		}
	}
	vkCmdBindDescriptorSets(command_buffer->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, vk_layout, bind_first, bind_count, &sets[skip], curr_dynamic_offset, dynamic_offsets);
}

void RenderingDeviceDriverVulkan::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdDispatch(command_buffer->vk_command_buffer, p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverVulkan::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *buf_info = (const BufferInfo *)p_indirect_buffer.id;
	vkCmdDispatchIndirect(command_buffer->vk_command_buffer, buf_info->vk_buffer, p_offset);
}

void RenderingDeviceDriverVulkan::command_compute_memory_barrier(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	if (unlikely(qualcomm_vk11_barrier_errata)) {
		static constexpr VkMemoryBarrier kFullBarrier = {
			VK_STRUCTURE_TYPE_MEMORY_BARRIER,
			nullptr,
			VK_ACCESS_MEMORY_WRITE_BIT,
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
		};
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0,
				1,
				&kFullBarrier,
				0,
				nullptr,
				0,
				nullptr);
		return;
	}
	// Per Vulkan spec, only SHADER_WRITE needs cache availability in srcAccessMask;
	// including SHADER_READ triggers redundant read-cache flushes on mobile TBDR GPUs.
	static constexpr VkMemoryBarrier kBarrier = {
		VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		nullptr,
		VK_ACCESS_SHADER_WRITE_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
	};
	vkCmdPipelineBarrier(
			command_buffer->vk_command_buffer,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
			0,
			1,
			&kBarrier,
			0,
			nullptr,
			0,
			nullptr);
}

void RenderingDeviceDriverVulkan::command_compute_memory_barrier_compute_only(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	if (unlikely(qualcomm_vk11_barrier_errata)) {
		static constexpr VkMemoryBarrier kFullBarrier = {
			VK_STRUCTURE_TYPE_MEMORY_BARRIER,
			nullptr,
			VK_ACCESS_MEMORY_WRITE_BIT,
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
		};
		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0,
				1,
				&kFullBarrier,
				0,
				nullptr,
				0,
				nullptr);
		return;
	}
	// Narrow compute-to-compute barrier for wave levels with no indirect dispatches:
	// omits DRAW_INDIRECT_BIT / INDIRECT_COMMAND_READ_BIT to avoid Adreno CP sync stalls.
	static constexpr VkMemoryBarrier kBarrier = {
		VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		nullptr,
		VK_ACCESS_SHADER_WRITE_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
	};
	vkCmdPipelineBarrier(
			command_buffer->vk_command_buffer,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0,
			1,
			&kBarrier,
			0,
			nullptr,
			0,
			nullptr);
}

// ----- PIPELINE -----

RDD::PipelineID RenderingDeviceDriverVulkan::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	ERR_FAIL_COND_V(p_specialization_constants.size() > 0 && !p_specialization_constants.ptr(), PipelineID());
	const ShaderInfo *shader_info = (const ShaderInfo *)p_shader.id;
	QA_PIPELINE_SCOPE(qa_driver, "driver/compute/%.82s", shader_info->name.utf8().get_data());

	VkComputePipelineCreateInfo pipeline_create_info = {};
	pipeline_create_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_create_info.stage = shader_info->vk_stages_create_info[0];
	pipeline_create_info.layout = shader_info->vk_pipeline_layout;

	VkPipelineShaderStageRequiredSubgroupSizeCreateInfo req_sg_info = {};
	_apply_compute_subgroup_size_control(shader_info->compute_local_size, shader_info->uses_subgroup_ops, pipeline_create_info.stage, req_sg_info);

	if (p_specialization_constants.size()) {
		VkSpecializationMapEntry *specialization_map_entries = ALLOCA_ARRAY(VkSpecializationMapEntry, p_specialization_constants.size());
		for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
			specialization_map_entries[i] = {};
			specialization_map_entries[i].constantID = p_specialization_constants[i].constant_id;
			specialization_map_entries[i].offset = (const char *)&p_specialization_constants[i].int_value - (const char *)p_specialization_constants.ptr();
			specialization_map_entries[i].size = sizeof(uint32_t);
		}

		VkSpecializationInfo *specialization_info = ALLOCA_SINGLE(VkSpecializationInfo);
		*specialization_info = {};
		specialization_info->dataSize = p_specialization_constants.size() * sizeof(PipelineSpecializationConstant);
		specialization_info->pData = p_specialization_constants.ptr();
		specialization_info->mapEntryCount = p_specialization_constants.size();
		specialization_info->pMapEntries = specialization_map_entries;

		pipeline_create_info.stage.pSpecializationInfo = specialization_info;
	}

	VkPipeline vk_pipeline = VK_NULL_HANDLE;
	VkResult err = VK_ERROR_UNKNOWN;
	bool compute_cache_hit = false;
	{
		VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
		VkPipelineCache vk_cache = cache_guard.vk_cache;
#ifdef ANDROID_ENABLED
		// Always serialize compute pipeline probes & compiles on Android Vulkan
		// vendors (Adreno libllvm-qgl, Mali cmpbe_v2, PowerVR) to avoid concurrent
		// VkPipelineCache lockups and multi-arena compiler RSS spikes.
		const bool lock_vendor = true;
		uint64_t compile_elapsed_usec = 0u;
#else
		const bool lock_vendor = serialize_pipeline_compiles;
#endif
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.lock();
		}
		if (pipeline_cache_control_support) {
			VkComputePipelineCreateInfo probe_ci = pipeline_create_info;
			probe_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
			QA_PIPELINE_SCOPE(qa_probe, "vk/probeCompute/%.78s", shader_info->name.utf8().get_data());
			VkResult probe_err = vkCreateComputePipelines(vk_device, vk_cache, 1, &probe_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &vk_pipeline);
			if (probe_err == VK_SUCCESS && vk_pipeline != VK_NULL_HANDLE) {
				compute_cache_hit = true;
				pipeline_cache_hits.fetch_add(1u, std::memory_order_relaxed);
			} else {
				vk_pipeline = VK_NULL_HANDLE;
			}
		}
		if (!compute_cache_hit) {
			pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
			active_pipeline_compiles.fetch_add(1u, std::memory_order_acq_rel);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t0 = _android_pipeline_ticks_usec();
#endif
			QA_PIPELINE_SCOPE(qa_create, "vk/createCompute/%.78s", shader_info->name.utf8().get_data());
			err = vkCreateComputePipelines(vk_device, vk_cache, 1, &pipeline_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &vk_pipeline);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t1 = _android_pipeline_ticks_usec();
			compile_elapsed_usec = compile_t1 >= compile_t0 ? (compile_t1 - compile_t0) : 0u;
#endif
			active_pipeline_compiles.fetch_sub(1u, std::memory_order_acq_rel);
		}
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.unlock();
		}
#ifdef ANDROID_ENABLED
		if (!compute_cache_hit) {
			_android_maybe_purge_vendor_compiler_heap(compile_elapsed_usec);
		}
#endif
	}
	if (compute_cache_hit) {
		return PipelineID(vk_pipeline);
	}
	ERR_FAIL_COND_V_MSG(err, PipelineID(), vformat("Couldn't create Vulkan compute pipelines for shader '%s' (VkResult error %d).", shader_info->name, err));

	if (pipeline_cache_control_support) {
		prewarm_dirty_pipelines.fetch_add(1u, std::memory_order_release);
	}

	return PipelineID(vk_pipeline);
}

void RenderingDeviceDriverVulkan::compute_pipelines_create_batch(VectorView<ShaderID> p_shaders, PipelineID *r_pipelines) {
	const uint32_t count = p_shaders.size();
	if (!r_pipelines || count == 0u) {
		return;
	}
	for (uint32_t i = 0; i < count; ++i) {
		r_pipelines[i] = PipelineID();
	}
	if (count == 1u) {
		r_pipelines[0] = compute_pipeline_create(p_shaders[0], VectorView<PipelineSpecializationConstant>());
		return;
	}

	LocalVector<VkComputePipelineCreateInfo> create_infos;
	LocalVector<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo> req_sg_infos;
	LocalVector<const ShaderInfo *> shader_infos;
	create_infos.resize(count);
	req_sg_infos.resize(count);
	shader_infos.resize(count);
	for (uint32_t i = 0; i < count; ++i) {
		const ShaderInfo *shader_info = (const ShaderInfo *)p_shaders[i].id;
		shader_infos[i] = shader_info;
		VkComputePipelineCreateInfo &ci = create_infos[i];
		ci = {};
		ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		ci.stage = shader_info->vk_stages_create_info[0];
		ci.layout = shader_info->vk_pipeline_layout;
		req_sg_infos[i] = {};
		_apply_compute_subgroup_size_control(shader_info->compute_local_size, shader_info->uses_subgroup_ops, ci.stage, req_sg_infos[i]);
	}

	LocalVector<VkPipeline> out_pipes;
	out_pipes.resize(count);
	for (uint32_t i = 0; i < count; ++i) {
		out_pipes[i] = VK_NULL_HANDLE;
	}

	LocalVector<VkComputePipelineCreateInfo> miss_infos;
	LocalVector<uint32_t> miss_indices;
	LocalVector<VkPipeline> miss_pipes;
	miss_infos.reserve(count);
	miss_indices.reserve(count);
	miss_pipes.reserve(count);

	VkResult batch_err = VK_SUCCESS;
#ifdef ANDROID_ENABLED
	uint64_t compile_elapsed_usec = 0u;
#endif
	{
		VulkanPipelineCacheUseGuard cache_guard(pipeline_cache_mutex, pipelines_cache.vk_cache, active_pipeline_cache_users);
		VkPipelineCache vk_cache = cache_guard.vk_cache;
#ifdef ANDROID_ENABLED
		const bool lock_vendor = true;
#else
		const bool lock_vendor = serialize_pipeline_compiles;
#endif
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.lock();
		}
		if (pipeline_cache_control_support && vk_cache != VK_NULL_HANDLE) {
			for (uint32_t i = 0; i < count; ++i) {
				VkComputePipelineCreateInfo probe_ci = create_infos[i];
				probe_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
				VkPipeline probed = VK_NULL_HANDLE;
				VkResult probe_err = vkCreateComputePipelines(vk_device, vk_cache, 1, &probe_ci, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), &probed);
				if (probe_err == VK_SUCCESS && probed != VK_NULL_HANDLE) {
					out_pipes[i] = probed;
					pipeline_cache_hits.fetch_add(1u, std::memory_order_relaxed);
				} else {
					pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
					miss_infos.push_back(create_infos[i]);
					miss_indices.push_back(i);
				}
			}
		} else {
			for (uint32_t i = 0; i < count; ++i) {
				pipeline_cache_misses.fetch_add(1u, std::memory_order_relaxed);
				miss_infos.push_back(create_infos[i]);
				miss_indices.push_back(i);
			}
		}

		const uint32_t miss_count = miss_infos.size();
		if (miss_count > 0u) {
			miss_pipes.resize(miss_count);
			for (uint32_t m = 0; m < miss_count; ++m) {
				miss_pipes[m] = VK_NULL_HANDLE;
			}
			active_pipeline_compiles.fetch_add(1u, std::memory_order_acq_rel);
#ifdef ANDROID_ENABLED
			const uint64_t compile_t0 = _android_pipeline_ticks_usec();
#endif
			batch_err = vkCreateComputePipelines(vk_device, vk_cache, miss_count, miss_infos.ptr(), VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE), miss_pipes.ptr());
#ifdef ANDROID_ENABLED
			const uint64_t compile_t1 = _android_pipeline_ticks_usec();
			compile_elapsed_usec = compile_t1 >= compile_t0 ? (compile_t1 - compile_t0) : 0u;
#endif
			active_pipeline_compiles.fetch_sub(1u, std::memory_order_acq_rel);
			for (uint32_t m = 0; m < miss_count; ++m) {
				out_pipes[miss_indices[m]] = miss_pipes[m];
			}
		}
		if (lock_vendor) {
			vendor_pipeline_compile_mutex.unlock();
		}
#ifdef ANDROID_ENABLED
		if (miss_count > 0u) {
			_android_maybe_purge_vendor_compiler_heap(compile_elapsed_usec);
		}
#endif
	}

	uint32_t created_misses = 0u;
	for (uint32_t m = 0; m < miss_indices.size(); ++m) {
		if (miss_pipes[m] != VK_NULL_HANDLE) {
			++created_misses;
		}
	}
	if (pipeline_cache_control_support && created_misses > 0u) {
		prewarm_dirty_pipelines.fetch_add(created_misses, std::memory_order_release);
	}
	if (batch_err != VK_SUCCESS) {
		ERR_PRINT(vformat("Couldn't create batched Vulkan compute pipelines (%d/%d missed, VkResult error %d).", int(miss_indices.size()), int(count), int(batch_err)));
	}
	for (uint32_t i = 0; i < count; ++i) {
		r_pipelines[i] = PipelineID(out_pipes[i]);
	}
}

/*****************/
/**** QUERIES ****/
/*****************/

// ----- TIMESTAMP -----

RDD::QueryPoolID RenderingDeviceDriverVulkan::timestamp_query_pool_create(uint32_t p_query_count) {
	VkQueryPoolCreateInfo query_pool_create_info = {};
	query_pool_create_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	query_pool_create_info.queryType = VK_QUERY_TYPE_TIMESTAMP;
	query_pool_create_info.queryCount = p_query_count;

	VkQueryPool vk_query_pool = VK_NULL_HANDLE;
	vkCreateQueryPool(vk_device, &query_pool_create_info, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_QUERY_POOL), &vk_query_pool);
	return RDD::QueryPoolID(vk_query_pool);
}

void RenderingDeviceDriverVulkan::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	vkDestroyQueryPool(vk_device, (VkQueryPool)p_pool_id.id, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_QUERY_POOL));
}

void RenderingDeviceDriverVulkan::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	ERR_FAIL_COND(p_query_count > 0 && !r_results);
	if (p_query_count == 0) {
		return;
	}
	VkResult res = vkGetQueryPoolResults(vk_device, (VkQueryPool)p_pool_id.id, 0, p_query_count, sizeof(uint64_t) * p_query_count, r_results, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
	if (res != VK_SUCCESS) {
		memset(r_results, 0, sizeof(uint64_t) * p_query_count);
		return;
	}
	if (timestamp_valid_bits > 0 && timestamp_valid_bits < 64) {
		const uint64_t mask = (uint64_t(1) << timestamp_valid_bits) - 1ull;
		for (uint32_t i = 0; i < p_query_count; ++i) {
			r_results[i] &= mask;
		}
	}
}

uint64_t RenderingDeviceDriverVulkan::timestamp_query_result_to_time(uint64_t p_result) {
	// This sucks because timestampPeriod multiplier is a float, while the timestamp is 64 bits nanosecs.
	// So, in cases like nvidia which give you enormous numbers and 1 as multiplier, multiplying is next to impossible.
	// Need to do 128 bits fixed point multiplication to get the right value.

	auto mult64to128 = [](uint64_t u, uint64_t v, uint64_t &h, uint64_t &l) {
		uint64_t u1 = (u & 0xffffffff);
		uint64_t v1 = (v & 0xffffffff);
		uint64_t t = (u1 * v1);
		uint64_t w3 = (t & 0xffffffff);
		uint64_t k = (t >> 32);

		u >>= 32;
		t = (u * v1) + k;
		k = (t & 0xffffffff);
		uint64_t w1 = (t >> 32);

		v >>= 32;
		t = (u1 * v) + k;
		k = (t >> 32);

		h = (u * v) + w1 + k;
		l = (t << 32) + w3;
	};

	uint64_t shift_bits = 16;
	uint64_t h = 0, l = 0;
	mult64to128(p_result, uint64_t(double(physical_device_properties.limits.timestampPeriod) * double(1 << shift_bits)), h, l);
	l >>= shift_bits;
	l |= h << (64 - shift_bits);

	return l;
}

void RenderingDeviceDriverVulkan::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdResetQueryPool(command_buffer->vk_command_buffer, (VkQueryPool)p_pool_id.id, 0, p_query_count);
}

void RenderingDeviceDriverVulkan::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	vkCmdWriteTimestamp(command_buffer->vk_command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)p_pool_id.id, p_index);
}

/****************/
/**** LABELS ****/
/****************/

void RenderingDeviceDriverVulkan::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
	if (likely(!debug_utils_enabled)) {
		return;
	}
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (!functions.CmdBeginDebugUtilsLabelEXT) {
		if (functions.CmdDebugMarkerBeginEXT) {
			// Debug marker extensions.
			VkDebugMarkerMarkerInfoEXT marker;
			marker.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
			marker.pNext = nullptr;
			marker.pMarkerName = p_label_name;
			marker.color[0] = p_color[0];
			marker.color[1] = p_color[1];
			marker.color[2] = p_color[2];
			marker.color[3] = p_color[3];
			functions.CmdDebugMarkerBeginEXT(command_buffer->vk_command_buffer, &marker);
		}
		return;
	}
	VkDebugUtilsLabelEXT label;
	label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
	label.pNext = nullptr;
	label.pLabelName = p_label_name;
	label.color[0] = p_color[0];
	label.color[1] = p_color[1];
	label.color[2] = p_color[2];
	label.color[3] = p_color[3];
	functions.CmdBeginDebugUtilsLabelEXT(command_buffer->vk_command_buffer, &label);
}

void RenderingDeviceDriverVulkan::command_end_label(CommandBufferID p_cmd_buffer) {
	if (likely(!debug_utils_enabled)) {
		return;
	}
	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (!functions.CmdEndDebugUtilsLabelEXT) {
		if (functions.CmdDebugMarkerEndEXT) {
			// Debug marker extensions.
			functions.CmdDebugMarkerEndEXT(command_buffer->vk_command_buffer);
		}
		return;
	}
	functions.CmdEndDebugUtilsLabelEXT(command_buffer->vk_command_buffer);
}

/****************/
/**** DEBUG *****/
/****************/
void RenderingDeviceDriverVulkan::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (p_data == BreadcrumbMarker::NONE) {
		return;
	}

	const CommandBufferInfo *command_buffer = (const CommandBufferInfo *)p_cmd_buffer.id;
	if (Engine::get_singleton()->is_accurate_breadcrumbs_enabled()) {
		// Force a full barrier so commands are not executed in parallel.
		// This will mean that the last breadcrumb to see was actually the
		// last (group of) command to be executed (hence, the one causing the crash).
		VkMemoryBarrier memoryBarrier;
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.pNext = nullptr;
		memoryBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
				VK_ACCESS_INDEX_READ_BIT |
				VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
				VK_ACCESS_UNIFORM_READ_BIT |
				VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
				VK_ACCESS_SHADER_READ_BIT |
				VK_ACCESS_SHADER_WRITE_BIT |
				VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
				VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_TRANSFER_READ_BIT |
				VK_ACCESS_TRANSFER_WRITE_BIT |
				VK_ACCESS_HOST_READ_BIT |
				VK_ACCESS_HOST_WRITE_BIT;
		memoryBarrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
				VK_ACCESS_INDEX_READ_BIT |
				VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
				VK_ACCESS_UNIFORM_READ_BIT |
				VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
				VK_ACCESS_SHADER_READ_BIT |
				VK_ACCESS_SHADER_WRITE_BIT |
				VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
				VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_TRANSFER_READ_BIT |
				VK_ACCESS_TRANSFER_WRITE_BIT |
				VK_ACCESS_HOST_READ_BIT |
				VK_ACCESS_HOST_WRITE_BIT;

		vkCmdPipelineBarrier(
				command_buffer->vk_command_buffer,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 1u, &memoryBarrier, 0u, nullptr, 0u, nullptr);
	}

	// We write to a circular buffer. If you're getting barrier sync errors here,
	// increase the value of BREADCRUMB_BUFFER_ENTRIES.
	vkCmdFillBuffer(command_buffer->vk_command_buffer, ((BufferInfo *)breadcrumb_buffer.id)->vk_buffer, breadcrumb_offset, sizeof(uint32_t), breadcrumb_id++);
	vkCmdFillBuffer(command_buffer->vk_command_buffer, ((BufferInfo *)breadcrumb_buffer.id)->vk_buffer, breadcrumb_offset + sizeof(uint32_t), sizeof(uint32_t), p_data);
	breadcrumb_offset += sizeof(uint32_t) * 2u;
	if (breadcrumb_offset >= BREADCRUMB_BUFFER_ENTRIES * sizeof(uint32_t) * 2u) {
		breadcrumb_offset = 0u;
	}
#endif
}

void RenderingDeviceDriverVulkan::on_device_lost() const {
	notify_session_device_lost();
	if (device_functions.GetDeviceFaultInfoEXT == nullptr) {
		_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "VK_EXT_device_fault not available.");
		return;
	}

	VkDeviceFaultCountsEXT fault_counts = {};
	fault_counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
	VkResult vkres = device_functions.GetDeviceFaultInfoEXT(vk_device, &fault_counts, nullptr);

	if (vkres != VK_SUCCESS) {
		_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "vkGetDeviceFaultInfoEXT returned " + itos(vkres) + " when getting fault count, skipping VK_EXT_device_fault report...");
		return;
	}

	String err_msg;
	VkDeviceFaultInfoEXT fault_info = {};
	fault_info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
	fault_info.pVendorInfos = fault_counts.vendorInfoCount
			? (VkDeviceFaultVendorInfoEXT *)memalloc(fault_counts.vendorInfoCount * sizeof(VkDeviceFaultVendorInfoEXT))
			: nullptr;
	fault_info.pAddressInfos =
			fault_counts.addressInfoCount
			? (VkDeviceFaultAddressInfoEXT *)memalloc(fault_counts.addressInfoCount * sizeof(VkDeviceFaultAddressInfoEXT))
			: nullptr;
	fault_counts.vendorBinarySize = 0;
	vkres = device_functions.GetDeviceFaultInfoEXT(vk_device, &fault_counts, &fault_info);
	if (vkres != VK_SUCCESS) {
		_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "vkGetDeviceFaultInfoEXT returned " + itos(vkres) + " when getting fault info, skipping VK_EXT_device_fault report...");
	} else {
		err_msg += "** Report from VK_EXT_device_fault **";
		err_msg += "\nDescription: " + String(fault_info.description);
		err_msg += "\nVendor infos:";
		for (uint32_t vd = 0; vd < fault_counts.vendorInfoCount; ++vd) {
			const VkDeviceFaultVendorInfoEXT *vendor_info = &fault_info.pVendorInfos[vd];
			err_msg += "\nInfo " + itos(vd);
			err_msg += "\n   Description: " + String(vendor_info->description);
			err_msg += "\n   Fault code : " + itos(vendor_info->vendorFaultCode);
			err_msg += "\n   Fault data : " + itos(vendor_info->vendorFaultData);
		}

		static constexpr const char *addressTypeNames[] = {
			"NONE",
			"READ_INVALID",
			"WRITE_INVALID",
			"EXECUTE_INVALID",
			"INSTRUCTION_POINTER_UNKNOWN",
			"INSTRUCTION_POINTER_INVALID",
			"INSTRUCTION_POINTER_FAULT",
		};
		err_msg += "\nAddresses info:";
		for (uint32_t ad = 0; ad < fault_counts.addressInfoCount; ++ad) {
			const VkDeviceFaultAddressInfoEXT *addr_info = &fault_info.pAddressInfos[ad];
			// From https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkDeviceFaultAddressInfoEXT.html
			const VkDeviceAddress lower = (addr_info->reportedAddress & ~(addr_info->addressPrecision - 1));
			const VkDeviceAddress upper = (addr_info->reportedAddress | (addr_info->addressPrecision - 1));
			err_msg += "\nInfo " + itos(ad);
			err_msg += "\n   Type            : " + String(addressTypeNames[addr_info->addressType]);
			err_msg += "\n   Reported address: " + itos(addr_info->reportedAddress);
			err_msg += "\n   Lower address   : " + itos(lower);
			err_msg += "\n   Upper address   : " + itos(upper);
			err_msg += "\n   Precision       : " + itos(addr_info->addressPrecision);
		}
	}

	_err_print_error(FUNCTION_STR, __FILE__, __LINE__, err_msg);

	if (fault_info.pVendorInfos) {
		memfree(fault_info.pVendorInfos);
	}
	if (fault_info.pAddressInfos) {
		memfree(fault_info.pAddressInfos);
	}

	_err_print_error(FUNCTION_STR, __FILE__, __LINE__, context_driver->get_driver_and_device_memory_report());
}

void RenderingDeviceDriverVulkan::print_lost_device_info() {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	{
		String error_msg = "Printing last known breadcrumbs in reverse order (last executed first).";
		if (!Engine::get_singleton()->is_accurate_breadcrumbs_enabled()) {
			error_msg += "\nSome of them might be inaccurate. Try running with --accurate-breadcrumbs for precise information.";
		}
		_err_print_error(FUNCTION_STR, __FILE__, __LINE__, error_msg);
	}

	uint8_t *breadcrumb_ptr = nullptr;
	VkResult map_result = VK_SUCCESS;

	vmaFlushAllocation(allocator, ((BufferInfo *)breadcrumb_buffer.id)->allocation.handle, 0, BREADCRUMB_BUFFER_ENTRIES * sizeof(uint32_t) * 2u);
	vmaInvalidateAllocation(allocator, ((BufferInfo *)breadcrumb_buffer.id)->allocation.handle, 0, BREADCRUMB_BUFFER_ENTRIES * sizeof(uint32_t) * 2u);
	{
		void *ptr = nullptr;
		map_result = vmaMapMemory(allocator, ((BufferInfo *)breadcrumb_buffer.id)->allocation.handle, &ptr);
		breadcrumb_ptr = reinterpret_cast<uint8_t *>(ptr);
	}

	if (breadcrumb_ptr && map_result == VK_SUCCESS) {
		uint32_t last_breadcrumb_offset = 0;
		{
			_err_print_error_asap("Searching last breadcrumb. We've sent up to ID: " + itos(breadcrumb_id - 1u));

			// Scan the whole buffer to find the offset with the highest ID.
			// That means that was the last one to be written.
			//
			// We use "breadcrumb_id - id" to account for wraparound.
			// e.g. breadcrumb_id = 2 and id = 4294967294; then 2 - 4294967294 = 4.
			// The one with the smallest difference is the closest to breadcrumb_id, which means it's
			// the last written command.
			uint32_t biggest_id = 0u;
			uint32_t smallest_id_diff = std::numeric_limits<uint32_t>::max();
			const uint32_t *breadcrumb_ptr32 = reinterpret_cast<const uint32_t *>(breadcrumb_ptr);
			for (size_t i = 0u; i < BREADCRUMB_BUFFER_ENTRIES; ++i) {
				const uint32_t id = breadcrumb_ptr32[i * 2u];
				const uint32_t id_diff = breadcrumb_id - id;
				if (id_diff < smallest_id_diff) {
					biggest_id = i;
					smallest_id_diff = id_diff;
				}
			}

			_err_print_error_asap("Last breadcrumb ID found: " + itos(breadcrumb_ptr32[biggest_id * 2u]));

			last_breadcrumb_offset = biggest_id * sizeof(uint32_t) * 2u;
		}

		const size_t entries_to_print = 8u; // Note: The value is arbitrary.
		for (size_t i = 0u; i < entries_to_print; ++i) {
			const uint32_t last_breadcrumb = *reinterpret_cast<uint32_t *>(breadcrumb_ptr + last_breadcrumb_offset + sizeof(uint32_t));
			const uint32_t phase = last_breadcrumb & uint32_t(~((1 << 16) - 1));
			const uint32_t user_data = last_breadcrumb & ((1 << 16) - 1);
			String error_msg = "Last known breadcrumb: ";

			switch (phase) {
				case BreadcrumbMarker::ALPHA_PASS:
					error_msg += "ALPHA_PASS";
					break;
				case BreadcrumbMarker::BLIT_PASS:
					error_msg += "BLIT_PASS";
					break;
				case BreadcrumbMarker::DEBUG_PASS:
					error_msg += "DEBUG_PASS";
					break;
				case BreadcrumbMarker::LIGHTMAPPER_PASS:
					error_msg += "LIGHTMAPPER_PASS";
					break;
				case BreadcrumbMarker::OPAQUE_PASS:
					error_msg += "OPAQUE_PASS";
					break;
				case BreadcrumbMarker::POST_PROCESSING_PASS:
					error_msg += "POST_PROCESSING_PASS";
					break;
				case BreadcrumbMarker::REFLECTION_PROBES:
					error_msg += "REFLECTION_PROBES";
					break;
				case BreadcrumbMarker::SHADOW_PASS_CUBE:
					error_msg += "SHADOW_PASS_CUBE";
					break;
				case BreadcrumbMarker::SHADOW_PASS_DIRECTIONAL:
					error_msg += "SHADOW_PASS_DIRECTIONAL";
					break;
				case BreadcrumbMarker::SKY_PASS:
					error_msg += "SKY_PASS";
					break;
				case BreadcrumbMarker::TRANSPARENT_PASS:
					error_msg += "TRANSPARENT_PASS";
					break;
				case BreadcrumbMarker::UI_PASS:
					error_msg += "UI_PASS";
					break;
				default:
					error_msg += "UNKNOWN_BREADCRUMB(" + itos((uint32_t)phase) + ')';
					break;
			}

			if (user_data != 0) {
				error_msg += " | User data: " + itos(user_data);
			}

			_err_print_error_asap(error_msg);

			if (last_breadcrumb_offset == 0u) {
				// Decrement last_breadcrumb_idx, wrapping underflow.
				last_breadcrumb_offset = BREADCRUMB_BUFFER_ENTRIES * sizeof(uint32_t) * 2u;
			}
			last_breadcrumb_offset -= sizeof(uint32_t) * 2u;
		}

		vmaUnmapMemory(allocator, ((BufferInfo *)breadcrumb_buffer.id)->allocation.handle);
		breadcrumb_ptr = nullptr;
	} else {
		_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "Couldn't map breadcrumb buffer. VkResult = " + itos(map_result));
	}
#endif
	on_device_lost();
}

inline String RenderingDeviceDriverVulkan::get_vulkan_result(VkResult err) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (err == VK_ERROR_OUT_OF_HOST_MEMORY) {
		return "VK_ERROR_OUT_OF_HOST_MEMORY";
	} else if (err == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
		return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	} else if (err == VK_ERROR_DEVICE_LOST) {
		return "VK_ERROR_DEVICE_LOST";
	} else if (err == VK_ERROR_SURFACE_LOST_KHR) {
		return "VK_ERROR_SURFACE_LOST_KHR";
	} else if (err == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) {
		return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
	}
#endif
	return itos(err);
}

/********************/
/**** SUBMISSION ****/
/********************/

void RenderingDeviceDriverVulkan::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	(void)p_frame_index;
	(void)p_frames_drawn;
	_poll_pending_wave_completions();
}

void RenderingDeviceDriverVulkan::end_segment() {
	_poll_pending_wave_completions();
}

/**************/
/**** MISC ****/
/**************/

void RenderingDeviceDriverVulkan::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	const RenderingContextDriverVulkan::Functions &functions = context_driver->functions_get();
	if (functions.SetDebugUtilsObjectNameEXT == nullptr && functions.DebugMarkerSetObjectNameEXT == nullptr) {
		return;
	}
	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			if (tex_info->allocation.handle) {
				_set_object_name(VK_OBJECT_TYPE_IMAGE, (uint64_t)tex_info->vk_view_create_info.image, p_name);
			}
			_set_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)tex_info->vk_view, p_name + " View");
		} break;
		case OBJECT_TYPE_SAMPLER: {
			_set_object_name(VK_OBJECT_TYPE_SAMPLER, p_driver_id.id, p_name);
		} break;
		case OBJECT_TYPE_BUFFER: {
			const BufferInfo *buf_info = (const BufferInfo *)p_driver_id.id;
			_set_object_name(VK_OBJECT_TYPE_BUFFER, (uint64_t)buf_info->vk_buffer, p_name);
			if (buf_info->vk_view) {
				_set_object_name(VK_OBJECT_TYPE_BUFFER_VIEW, (uint64_t)buf_info->vk_view, p_name + " View");
			}
		} break;
		case OBJECT_TYPE_SHADER: {
			const ShaderInfo *shader_info = (const ShaderInfo *)p_driver_id.id;
			MutexLock lock(layout_cache_mutex);
			for (uint32_t i = 0; i < shader_info->vk_descriptor_set_layouts.size(); i++) {
				const uint64_t dsl_handle = (uint64_t)shader_info->vk_descriptor_set_layouts[i];
				if (dsl_handle != 0 && !named_pooled_dsls.has(dsl_handle)) {
					named_pooled_dsls.insert(dsl_handle);
					_set_object_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, dsl_handle, p_name);
				}
			}
			const uint64_t pl_handle = (uint64_t)shader_info->vk_pipeline_layout;
			if (pl_handle != 0 && !named_pooled_pipeline_layouts.has(pl_handle)) {
				named_pooled_pipeline_layouts.insert(pl_handle);
				_set_object_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT, pl_handle, p_name + " Pipeline Layout");
			}
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			const UniformSetInfo *usi = (const UniformSetInfo *)p_driver_id.id;
			_set_object_name(VK_OBJECT_TYPE_DESCRIPTOR_SET, (uint64_t)usi->vk_descriptor_set, p_name);
		} break;
		case OBJECT_TYPE_PIPELINE: {
			_set_object_name(VK_OBJECT_TYPE_PIPELINE, (uint64_t)p_driver_id.id, p_name);
		} break;
		case OBJECT_TYPE_ACCELERATION_STRUCTURE: {
			const AccelerationStructureInfo *asi = (const AccelerationStructureInfo *)p_driver_id.id;
			_set_object_name(VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR, (uint64_t)asi->vk_acceleration_structure, p_name);
		} break;
		case OBJECT_TYPE_RAYTRACING_PIPELINE: {
			_set_object_name(VK_OBJECT_TYPE_PIPELINE, (uint64_t)p_driver_id.id, p_name);
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}
}

uint64_t RenderingDeviceDriverVulkan::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	switch (p_type) {
		case DRIVER_RESOURCE_LOGICAL_DEVICE: {
			return (uint64_t)vk_device;
		}
		case DRIVER_RESOURCE_PHYSICAL_DEVICE: {
			return (uint64_t)physical_device;
		}
		case DRIVER_RESOURCE_TOPMOST_OBJECT: {
			return (uint64_t)context_driver->instance_get();
		}
		case DRIVER_RESOURCE_COMMAND_QUEUE: {
			const CommandQueue *queue_info = (const CommandQueue *)p_driver_id.id;
			return (uint64_t)queue_families[queue_info->queue_family][queue_info->queue_index].queue;
		}
		case DRIVER_RESOURCE_QUEUE_FAMILY: {
			return uint32_t(p_driver_id.id) - 1;
		}
		case DRIVER_RESOURCE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->vk_view_create_info.image;
		}
		case DRIVER_RESOURCE_TEXTURE_VIEW: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->vk_view;
		}
		case DRIVER_RESOURCE_TEXTURE_DATA_FORMAT: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->vk_view_create_info.format;
		}
		case DRIVER_RESOURCE_SAMPLER:
		case DRIVER_RESOURCE_UNIFORM_SET:
		case DRIVER_RESOURCE_BUFFER:
		case DRIVER_RESOURCE_COMPUTE_PIPELINE:
		case DRIVER_RESOURCE_RENDER_PIPELINE: {
			return p_driver_id.id;
		}
		default: {
			return 0;
		}
	}
}

uint64_t RenderingDeviceDriverVulkan::get_total_memory_used() {
	const VkPhysicalDeviceMemoryProperties *memory_properties = nullptr;
	vmaGetMemoryProperties(allocator, &memory_properties);

	VmaBudget *budgets = ALLOCA_ARRAY(VmaBudget, memory_properties->memoryHeapCount);
	vmaGetHeapBudgets(allocator, budgets);

	uint64_t total_memory_used = 0;
	for (uint32_t i = 0; i < memory_properties->memoryHeapCount; i++) {
		total_memory_used += budgets[i].statistics.allocationBytes;
	}

	return total_memory_used;
}

uint64_t RenderingDeviceDriverVulkan::get_lazily_memory_used() {
	return vmaCalculateLazilyAllocatedBytes(allocator);
}

uint64_t RenderingDeviceDriverVulkan::limit_get(Limit p_limit) {
	const VkPhysicalDeviceLimits &limits = physical_device_properties.limits;
	uint64_t safe_unbounded = ((uint64_t)1 << 30);
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return limits.maxBoundDescriptorSets;
		case LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS:
			return limits.maxColorAttachments;
		case LIMIT_MAX_TEXTURES_PER_UNIFORM_SET:
			return limits.maxDescriptorSetSampledImages;
		case LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET:
			return limits.maxDescriptorSetSamplers;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET:
			return limits.maxDescriptorSetStorageBuffers;
		case LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET:
			return limits.maxDescriptorSetStorageImages;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET:
			return limits.maxDescriptorSetUniformBuffers;
		case LIMIT_MAX_DRAW_INDEXED_INDEX:
			return limits.maxDrawIndexedIndexValue;
		case LIMIT_MAX_FRAMEBUFFER_HEIGHT:
			return limits.maxFramebufferHeight;
		case LIMIT_MAX_FRAMEBUFFER_WIDTH:
			return limits.maxFramebufferWidth;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return limits.maxImageArrayLayers;
		case LIMIT_MAX_TEXTURE_SIZE_1D:
			return limits.maxImageDimension1D;
		case LIMIT_MAX_TEXTURE_SIZE_2D:
			return limits.maxImageDimension2D;
		case LIMIT_MAX_TEXTURE_SIZE_3D:
			return limits.maxImageDimension3D;
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
			return limits.maxImageDimensionCube;
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
			return limits.maxPerStageDescriptorSampledImages;
		case LIMIT_MAX_SAMPLERS_PER_SHADER_STAGE:
			return limits.maxPerStageDescriptorSamplers;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE:
			return limits.maxPerStageDescriptorStorageBuffers;
		case LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE:
			return limits.maxPerStageDescriptorStorageImages;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_SHADER_STAGE:
			return limits.maxPerStageDescriptorUniformBuffers;
		case LIMIT_MAX_PUSH_CONSTANT_SIZE:
			return limits.maxPushConstantsSize;
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return limits.maxUniformBufferRange;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTE_OFFSET:
			return limits.maxVertexInputAttributeOffset;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTES:
			return limits.maxVertexInputAttributes;
		case LIMIT_MAX_VERTEX_INPUT_BINDINGS:
			return limits.maxVertexInputBindings;
		case LIMIT_MAX_VERTEX_INPUT_BINDING_STRIDE:
			return limits.maxVertexInputBindingStride;
		case LIMIT_MIN_UNIFORM_BUFFER_OFFSET_ALIGNMENT:
			return limits.minUniformBufferOffsetAlignment;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return limits.maxComputeWorkGroupCount[0];
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return limits.maxComputeWorkGroupCount[1];
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return limits.maxComputeWorkGroupCount[2];
		case LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS:
			return limits.maxComputeWorkGroupInvocations;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return limits.maxComputeWorkGroupSize[0];
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return limits.maxComputeWorkGroupSize[1];
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return limits.maxComputeWorkGroupSize[2];
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return limits.maxComputeSharedMemorySize;
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_X:
			return limits.maxViewportDimensions[0];
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_Y:
			return limits.maxViewportDimensions[1];
		case LIMIT_SUBGROUP_SIZE:
			return subgroup_capabilities.size;
		case LIMIT_SUBGROUP_MIN_SIZE:
			return subgroup_capabilities.min_size;
		case LIMIT_SUBGROUP_MAX_SIZE:
			return subgroup_capabilities.max_size;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return subgroup_capabilities.supported_stages_flags_rd();
		case LIMIT_SUBGROUP_OPERATIONS:
			return subgroup_capabilities.supported_operations_flags_rd();
		case LIMIT_MAX_SHADER_VARYINGS:
			// The Vulkan spec states that built in varyings like gl_FragCoord should count against this, but in
			// practice, that doesn't seem to be the case. The validation layers don't even complain.
			return MIN(limits.maxVertexOutputComponents / 4, limits.maxFragmentInputComponents / 4);
		default: {
#ifdef DEV_ENABLED
			WARN_PRINT("Returning maximum value for unknown limit " + itos(p_limit) + ".");
#endif
			return safe_unbounded;
		}
	}
}

uint64_t RenderingDeviceDriverVulkan::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return (uint64_t)MAX((uint64_t)16, physical_device_properties.limits.optimalBufferCopyOffsetAlignment);
		case API_TRAIT_SHADER_CHANGE_INVALIDATION:
			return (uint64_t)SHADER_CHANGE_INVALIDATION_INCOMPATIBLE_SETS_PLUS_CASCADE;
		case API_TRAIT_ACCELERATION_STRUCTURE_INSTANCE_SIZE:
			return sizeof(VkAccelerationStructureInstanceKHR);
		case API_TRAIT_SHADER_GROUP_HANDLE_SIZE:
			return raytracing_capabilities.shader_group_handle_size;
		case API_TRAIT_SHADER_GROUP_HANDLE_ALIGNMENT:
			return raytracing_capabilities.shader_group_handle_alignment;
		case API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT:
			return raytracing_capabilities.shader_group_base_alignment;
		case API_TRAIT_COALESCE_COMPUTE_PASSES:
			return true;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverVulkan::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return shader_capabilities.shader_float16_is_supported && physical_device_features.shaderInt16 && storage_buffer_capabilities.storage_buffer_16_bit_access_is_supported;
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			return true;
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			return buffer_device_address_support;
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
#if (defined(MACOS_ENABLED) || defined(APPLE_EMBEDDED_ENABLED))
			// MoltenVK has previously had issues with 32-bit atomics on images.
			return false;
#else
			return true;
#endif
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return vulkan_memory_model_support && vulkan_memory_model_device_scope_support;
		case SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE:
			return framebuffer_depth_resolve;
		case SUPPORTS_POINT_SIZE:
			return true;
		case SUPPORTS_RAY_QUERY:
#if VULKAN_RAYTRACING_ENABLED
			return acceleration_structure_capabilities.acceleration_structure_support && ray_query_support && buffer_device_address_support;
#else
			return false;
#endif
		case SUPPORTS_RAYTRACING_PIPELINE:
			return acceleration_structure_capabilities.acceleration_structure_support && raytracing_capabilities.raytracing_pipeline_support;
		case SUPPORTS_HDR_OUTPUT:
#if defined(WINDOWS_ENABLED)
			// When using a Vulkan swapchain on Windows, some configurations
			// involving integrated GPU hardware do not function correctly
			// with HDR output.
			return false;
#elif defined(APPLE_EMBEDDED_ENABLED)
			// HDR output with Vulkan currently does not function correctly on iOS. (Tested on iPhone 13 Pro, iOS 26.3.1(a))
			return false;
#else
			return context_driver->is_colorspace_supported();
#endif // defined(WINDOWS_ENABLED)
		case SUPPORTS_GPU_MAPPABLE_BUFFER:
			return device_local_host_visible_host_coherent_memory_support;
		case SUPPORTS_DEPTH_INPUT_ATTACHMENT:
			return device_functions.CreateRenderPass2KHR != nullptr;
		case SUPPORTS_DUAL_SRC_BLEND:
			return physical_device_features.dualSrcBlend != VK_FALSE;
		default:
			return false;
	}
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverVulkan::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverVulkan::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverVulkan::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverVulkan::get_api_name() const {
	return "Vulkan";
}

String RenderingDeviceDriverVulkan::get_api_version() const {
	uint32_t api_version = physical_device_properties.apiVersion;
	return vformat("%d.%d.%d", VK_API_VERSION_MAJOR(api_version), VK_API_VERSION_MINOR(api_version), VK_API_VERSION_PATCH(api_version));
}

String RenderingDeviceDriverVulkan::get_pipeline_cache_uuid() const {
	return pipeline_cache_id;
}

const RDD::Capabilities &RenderingDeviceDriverVulkan::get_capabilities() const {
	return device_capabilities;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverVulkan::get_shader_container_format() const {
	return shader_container_format;
}

bool RenderingDeviceDriverVulkan::is_composite_alpha_supported(CommandQueueID p_queue) const {
	if (has_comp_alpha.has((uint64_t)p_queue.id)) {
		return has_comp_alpha[(uint64_t)p_queue.id];
	}
	return false;
}

RenderingDeviceDriver::DriverWorkarounds RenderingDeviceDriverVulkan::get_driver_workarounds() const {
	return driver_workarounds;
}

/******************/

RenderingDeviceDriverVulkan::RenderingDeviceDriverVulkan(RenderingContextDriverVulkan *p_context_driver) {
	DEV_ASSERT(p_context_driver != nullptr);

	context_driver = p_context_driver;
#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
	constexpr bool kIsMobileDescriptorPoolFloor = true;
#else
	constexpr bool kIsMobileDescriptorPoolFloor = false;
#endif
	max_descriptor_sets_per_pool = vulkan_resolve_max_descriptor_sets_per_pool(uint32_t(GLOBAL_GET("rendering/rendering_device/vulkan/max_descriptors_per_pool")), kIsMobileDescriptorPoolFloor);
}

RenderingDeviceDriverVulkan::~RenderingDeviceDriverVulkan() {
	_join_prewarm_tasks();
	{
		MutexLock descriptor_lock(descriptor_set_mutex);
		CRASH_COND_MSG(qualification_unknown_descriptors != 0, "Vulkan descriptor returns remain unknown at driver destruction.");
	}
	{
		LocalVector<PendingWaveCompletion> remaining_waves;
		{
			MutexLock lock(native_call_mutex);
			for (uint32_t i = 0; i < native_calls.size(); ++i) {
				if (!native_calls[i]->wave_completions.is_empty()) {
					const uint32_t drained = native_calls[i]->wave_completions.size();
					for (uint32_t w = 0; w < drained; ++w) {
						remaining_waves.push_back(native_calls[i]->wave_completions[w]);
					}
					native_calls[i]->wave_completions.clear();
					pending_wave_completion_count.fetch_sub(drained, std::memory_order_acq_rel);
				}
			}
			for (uint32_t i = 0; i < free_native_fences.size(); ++i) {
				if (free_native_fences[i] != VK_NULL_HANDLE) {
					vkDestroyFence(vk_device, free_native_fences[i], VKC::get_allocation_callbacks(VK_OBJECT_TYPE_FENCE));
				}
			}
			free_native_fences.clear();
		}
		if (!remaining_waves.is_empty()) {
			_dispatch_wave_completions(remaining_waves, false);
		}
	}
	CRASH_COND_MSG(!native_calls.is_empty(), "Vulkan native completion sources or observers remain at driver destruction.");
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (breadcrumb_buffer != BufferID()) {
		buffer_free(breadcrumb_buffer);
	}
#endif
	if (zero_staging_buffer != BufferID()) {
		buffer_free(zero_staging_buffer);
		zero_staging_buffer = BufferID();
		zero_staging_buffer_info.store(nullptr, std::memory_order_release);
	}
	_destroy_bda_transfer_pipelines();

	if (powervr_rogue_shader_crash_workaround_mutex) {
		memdelete(powervr_rogue_shader_crash_workaround_mutex);
	}

	while (small_allocs_pools.size()) {
		HashMap<uint32_t, VmaPool>::Iterator E = small_allocs_pools.begin();
		vmaDestroyPool(allocator, E->value);
		small_allocs_pools.remove(E);
	}
	vmaDestroyAllocator(allocator);

	// Destroy any warm empty non-linear descriptor pools kept by hysteresis.
	for (KeyValue<DescriptorSetPoolKey, HashMap<VkDescriptorPool, uint32_t>> &pools : descriptor_set_pools) {
		for (KeyValue<VkDescriptorPool, uint32_t> &descriptor_pool : pools.value) {
			vkDestroyDescriptorPool(vk_device, descriptor_pool.key, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_POOL));
		}
	}
	descriptor_set_pools.clear();

	// Destroy linearly allocated descriptor pools.
	for (KeyValue<int, DescriptorSetPools> &pool_map : linear_descriptor_set_pools) {
		for (KeyValue<DescriptorSetPoolKey, HashMap<VkDescriptorPool, uint32_t>> pools : pool_map.value) {
			for (KeyValue<VkDescriptorPool, uint32_t> descriptor_pool : pools.value) {
				vkDestroyDescriptorPool(vk_device, descriptor_pool.key, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_POOL));
			}
		}
	}

	if (vk_device != VK_NULL_HANDLE) {
		{
			MutexLock lock(layout_cache_mutex);
			for (const KeyValue<PipelineLayoutKey, VkPipelineLayout> &E : pipeline_layout_cache) {
				if (E.value != VK_NULL_HANDLE) {
					vkDestroyPipelineLayout(vk_device, E.value, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_PIPELINE_LAYOUT));
				}
			}
			pipeline_layout_cache.clear();
			for (const KeyValue<DescriptorSetLayoutKey, VkDescriptorSetLayout> &E : descriptor_set_layout_cache) {
				if (E.value != VK_NULL_HANDLE) {
					vkDestroyDescriptorSetLayout(vk_device, E.value, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT));
				}
			}
			descriptor_set_layout_cache.clear();
			named_pooled_dsls.clear();
			named_pooled_pipeline_layouts.clear();
		}
		vkDestroyDevice(vk_device, VKC::get_allocation_callbacks(VK_OBJECT_TYPE_DEVICE));
	}
}
