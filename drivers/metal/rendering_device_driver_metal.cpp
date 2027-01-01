/**************************************************************************/
/*  rendering_device_driver_metal.cpp                                     */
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

/**************************************************************************/
/*                                                                        */
/* Portions of this code were derived from MoltenVK.                      */
/*                                                                        */
/* Copyright (c) 2015-2023 The Brenwill Workshop Ltd.                     */
/* (http://www.brenwill.com)                                              */
/*                                                                        */
/* Licensed under the Apache License, Version 2.0 (the "License");        */
/* you may not use this file except in compliance with the License.       */
/* You may obtain a copy of the License at                                */
/*                                                                        */
/*     http://www.apache.org/licenses/LICENSE-2.0                         */
/*                                                                        */
/* Unless required by applicable law or agreed to in writing, software    */
/* distributed under the License is distributed on an "AS IS" BASIS,      */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or        */
/* implied. See the License for the specific language governing           */
/* permissions and limitations under the License.                         */
/**************************************************************************/

#include "rendering_device_driver_metal.h"

#include <os/signpost.h>

extern os_log_t LOG_DRIVER;

#include "core/extension/gdextension_library_exit_guard.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "core/version.h"

#ifdef __APPLE__
#include <malloc/malloc.h>
#include <pwd.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#if TARGET_OS_OSX
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif
#endif
#if defined(IOS_ENABLED)
#include <mach/mach.h>
#include <malloc/malloc.h>
#endif

Mutex RenderingDeviceDriverMetal::archive_disk_flush_mutex;
thread_local LocalVector<RenderingDeviceDriverMetal::CompletionRecord *> *RenderingDeviceDriverMetal::active_completion_records = nullptr;
thread_local uint64_t RenderingDeviceDriverMetal::active_native_serial = 0;
thread_local uint32_t RenderingDeviceDriverMetal::active_native_serial_count = 0;
thread_local uint32_t *RenderingDeviceDriverMetal::active_native_issue_count = nullptr;
uint64_t RenderingDeviceDriverMetal::reserve_native_call_serials(uint32_t count) {
	if (!count) {
		return 0;
	}
	uint64_t current = next_native_call_serial.load();
	while (current) {
		if (uint64_t(count - 1) > UINT64_MAX - current) {
			return 0;
		}
		const uint64_t next = current + count;
		if (next_native_call_serial.compare_exchange_weak(current, next)) {
			return current;
		}
	}
	return 0;
}
RenderingDeviceDriver::FencePollResult RenderingDeviceDriverMetal::native_call_poll(uint64_t serial) {
	FencePollResult out;
	if (!serial) {
		return out;
	}
	if (native_call_blocking_allowed()) {
		completion_records_mutex.lock();
	} else if (!completion_records_mutex.try_lock()) {
		return out;
	}
	for (auto *record : completion_records) {
		if (record->serial == serial) {
			out.completed_serial = record->serial;
			if (!record->completed.load() && record->command_buffer) {
				publish_command_buffer_status(record, record->command_buffer.get());
			}
			if (record->completed.load()) {
				out.completed = !record->failed.load();
				out.native_error = record->failed.load();
				out.native_code = record->native_code.load();
				// The exact registered command's completion callback is an authoritative
				// acceptance resolution for Metal's void commit, unlike a quiet tail fence.
				if (out.completed) {
					out.resolved_issue = IssueFact::KnownAccepted;
				}
			}
			break;
		}
	}
	completion_records_mutex.unlock();
	return out;
}
void RenderingDeviceDriverMetal::publish_command_buffer_status(CompletionRecord *p_record, MTL::CommandBuffer *p_command_buffer) {
	if (!p_record || !p_command_buffer) {
		return;
	}
	const MTL::CommandBufferStatus status = p_command_buffer->status();
	if (status != MTL::CommandBufferStatusCompleted && status != MTL::CommandBufferStatusError) {
		return;
	}
	p_record->native_code.store(static_cast<int64_t>(status), std::memory_order_relaxed);
	p_record->failed.store(status != MTL::CommandBufferStatusCompleted, std::memory_order_relaxed);
	p_record->completed.store(true, std::memory_order_release);
}

void RenderingDeviceDriverMetal::release_completion_record(CompletionRecord *p_record) {
	if (p_record && p_record->live_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
		memdelete(p_record);
	}
}

RenderingDeviceDriver::FencePollResult RenderingDeviceDriverMetal::native_call_wait(uint64_t serial) {
	NS::SharedPtr<MTL::CommandBuffer> command;
	uint32_t active_records = 0;
	{
		MutexLock lock(completion_records_mutex);
		active_records = completion_records.size();
		for (auto *record : completion_records) {
			if (record->serial == serial) {
				command = record->command_buffer;
				break;
			}
		}
	}
	if (!command) {
#ifndef TESTS_ENABLED
		static std::atomic<uint32_t> missing_diag_count{ 0 };
		const uint32_t diag_n = missing_diag_count.fetch_add(1, std::memory_order_relaxed);
		if (diag_n < 8 || (diag_n % 256) == 0) {
			print_error(String("[BUG-119B] Metal native_call_wait missing completion record: serial=") + itos(int64_t(serial)) +
					" active_records=" + itos(int64_t(active_records)) + " occ=" + itos(int64_t(diag_n + 1)));
		}
#else
		(void)active_records;
#endif
		FencePollResult missing;
		missing.completed = false;
		missing.native_error = true;
		missing.completed_serial = 0;
		missing.native_code = ERR_DOES_NOT_EXIST;
		missing.resolved_issue = IssueFact::NotIssued;
		return missing;
	}
	const os_signpost_id_t qa_signpost_HostNativeWait = os_signpost_id_generate(LOG_DRIVER);
	os_signpost_interval_begin(LOG_DRIVER, qa_signpost_HostNativeWait, "HostNativeWait");
	command->waitUntilCompleted();
	os_signpost_interval_end(LOG_DRIVER, qa_signpost_HostNativeWait, "HostNativeWait");
	FencePollResult out;
	{
		MutexLock lock(completion_records_mutex);
		for (auto *record : completion_records) {
			if (record->serial == serial) {
				publish_command_buffer_status(record, command.get());
				const bool done = record->completed.load(std::memory_order_acquire);
				out.completed_serial = serial;
				out.native_error = record->failed.load(std::memory_order_relaxed);
				out.completed = done && !out.native_error;
				out.native_code = record->native_code.load(std::memory_order_relaxed);
				if (out.completed) {
					out.resolved_issue = IssueFact::KnownAccepted;
				}
				return out;
			}
		}
	}
	const MTL::CommandBufferStatus status = command->status();
	out.completed_serial = serial;
	out.native_code = static_cast<int64_t>(status);
	out.native_error = (status != MTL::CommandBufferStatusCompleted);
	out.completed = (status == MTL::CommandBufferStatusCompleted);
	if (out.completed) {
		out.resolved_issue = IssueFact::KnownAccepted;
	}
	return out;
}
Error RenderingDeviceDriverMetal::native_call_recycle(uint64_t serial) {
	if (!serial) {
		return ERR_INVALID_PARAMETER;
	}
	if (!completion_records_mutex.try_lock()) {
		return ERR_BUSY;
	}
	for (uint32_t i = 0; i < completion_records.size(); ++i) {
		auto *record = completion_records[i];
		if (record->serial != serial) {
			continue;
		}
		if (!record->completed.load() || record->failed.load()) {
			completion_records_mutex.unlock();
			return ERR_BUSY;
		}
		// The original fence owns these pointers until its checked recycle. Calls
		// without a fence are retired by the original frame's successful observation.
		if (!record->fence_owned.load()) {
			record->retired.store(true);
			if (!record->observers) {
				completion_records.remove_at(i);
				release_completion_record(record);
			}
		}
		completion_records_mutex.unlock();
		return OK;
	}
	completion_records_mutex.unlock();
	return ERR_DOES_NOT_EXIST;
}

Error RenderingDeviceDriverMetal::native_call_recycle_wait(uint64_t serial) {
	if (!serial) {
		return ERR_INVALID_PARAMETER;
	}
	MutexLock lock(completion_records_mutex);
	for (uint32_t i = 0; i < completion_records.size(); ++i) {
		auto *record = completion_records[i];
		if (record->serial != serial) {
			continue;
		}
		if (!record->completed.load() || record->failed.load()) {
			return ERR_BUSY;
		}
		if (!record->fence_owned.load()) {
			record->retired.store(true);
			if (!record->observers) {
				completion_records.remove_at(i);
				release_completion_record(record);
			}
		}
		return OK;
	}
	return ERR_DOES_NOT_EXIST;
}

Error RenderingDeviceDriverMetal::native_call_retain(uint64_t serial) {
	if (!serial) {
		return ERR_INVALID_PARAMETER;
	}
	if (native_call_blocking_allowed()) {
		completion_records_mutex.lock();
	} else if (!completion_records_mutex.try_lock()) {
		return ERR_BUSY;
	}
	for (auto *record : completion_records) {
		if (record->serial == serial) {
			if (record->observers == UINT32_MAX) {
				completion_records_mutex.unlock();
				return ERR_PARAMETER_RANGE_ERROR;
			}
			++record->observers;
			completion_records_mutex.unlock();
			return OK;
		}
	}
	completion_records_mutex.unlock();
	return ERR_DOES_NOT_EXIST;
}
Error RenderingDeviceDriverMetal::native_call_release(uint64_t serial) {
	if (!serial) {
		return ERR_INVALID_PARAMETER;
	}
	if (native_call_blocking_allowed()) {
		completion_records_mutex.lock();
	} else if (!completion_records_mutex.try_lock()) {
		return ERR_BUSY;
	}
	for (uint32_t i = 0; i < completion_records.size(); ++i) {
		auto *record = completion_records[i];
		if (record->serial != serial) {
			continue;
		}
		if (!record->observers) {
			completion_records_mutex.unlock();
			return ERR_DOES_NOT_EXIST;
		}
		--record->observers;
		if (!record->observers && record->retired.load()) {
			completion_records.remove_at(i);
			release_completion_record(record);
		}
		completion_records_mutex.unlock();
		return OK;
	}
	completion_records_mutex.unlock();
	return ERR_DOES_NOT_EXIST;
}

RenderingDeviceDriverMetal::CompletionRecord *RenderingDeviceDriverMetal::register_completion_record(MTL::CommandBuffer *p_command_buffer, uint64_t p_serial, bool p_collection_locked, bool p_independent_source) {
	const bool batch_source = active_completion_records && !p_independent_source;
	const uint64_t serial = batch_source ? (active_native_serial_count ? (--active_native_serial_count, active_native_serial++) : 0) : reserve_native_call_serials(1);
	if (!serial || (!batch_source && admit_native_source(serial, p_independent_source) != OK)) {
		return nullptr;
	}

	uint64_t registry = 0, epoch = 0;
	session_loss_identity(registry, epoch);
	CompletionRecord *record = memnew(CompletionRecord);
	record->serial = serial;
	record->command_buffer = NS::RetainPtr(p_command_buffer);
	p_command_buffer->addCompletedHandler([registry, epoch, record](MTL::CommandBuffer *p_completed) {
		if (p_completed) {
			NS::Error *error = p_completed->error();
			if (error && error->code() == MTL::CommandBufferErrorDeviceRemoved) {
				notify_session_device_lost(registry, epoch);
			}
		}
		publish_command_buffer_status(record, p_completed);
		release_completion_record(record);
	});
	if (!p_collection_locked) {
		completion_records_mutex.lock();
	}
	completion_records.push_back(record);
	if (batch_source) {
		active_completion_records->push_back(record);
	}
	if (!p_collection_locked) {
		completion_records_mutex.unlock();
	}
	return record;
}

bool RenderingDeviceDriverMetal::completion_records_complete(const LocalVector<CompletionRecord *> &p_records) const {
	MutexLock lock(const_cast<Mutex &>(completion_records_mutex));
	for (CompletionRecord *record : p_records) {
		if (!record->completed.load() && record->command_buffer) {
			publish_command_buffer_status(record, record->command_buffer.get());
		}
		if (!record->completed.load() || record->failed.load()) {
			return false;
		}
	}
	return true;
}

bool RenderingDeviceDriverMetal::completion_records_failed(const LocalVector<CompletionRecord *> &p_records, int64_t &r_native_code) const {
	MutexLock lock(const_cast<Mutex &>(completion_records_mutex));
	for (CompletionRecord *record : p_records) {
		if (record->completed.load() && record->failed.load()) {
			r_native_code = record->native_code.load();
			return true;
		}
	}
	return false;
}

void RenderingDeviceDriverMetal::retire_completion_records(const LocalVector<CompletionRecord *> &p_records) {
	MutexLock lock(completion_records_mutex);
	for (CompletionRecord *record : p_records) {
		if (!record->completed.load() || record->retired.exchange(true)) {
			continue;
		}
		record->fence_owned.store(false);
		if (record->observers) {
			continue;
		}
		for (uint32_t i = 0; i < completion_records.size(); i++) {
			if (completion_records[i] == record) {
				completion_records.remove_at(i);
				break;
			}
		}
		release_completion_record(record);
	}
}

void RenderingDeviceDriverMetal::drain_completion_records() {
	LocalVector<CompletionRecord *> records;
	{
		MutexLock lock(completion_records_mutex);
		for (auto *record : completion_records) {
			GDExtensionDeviceExit::require_close_success(record->observers ? ERR_BUSY : OK, GDExtensionDeviceExit::CloseRoute::LAST_REF);
		}
		records = std::move(completion_records);
	}
	// Wait outside the collection lock and before the derived driver releases
	// command-buffer wrappers and their scratch resources. live_refs keeps each
	// record alive until both this drain and Metal's async completion handler finish.
	for (CompletionRecord *record : records) {
		const os_signpost_id_t qa_signpost_DrainRecord = os_signpost_id_generate(LOG_DRIVER);
		os_signpost_interval_begin(LOG_DRIVER, qa_signpost_DrainRecord, "DrainRecord");
		record->command_buffer->waitUntilCompleted();
		os_signpost_interval_end(LOG_DRIVER, qa_signpost_DrainRecord, "DrainRecord");
		publish_command_buffer_status(record, record->command_buffer.get());
		release_completion_record(record);
	}
}

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "drivers/apple/foundation_helpers.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_context_driver_metal.h"
#include "drivers/metal/rendering_shader_container_metal.h"

#include <Metal/Metal.hpp>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <os/signpost.h>

#include <algorithm>
#include <string>

#ifndef MTLGPUAddress
typedef uint64_t MTLGPUAddress;
#endif

static bool class_conforms_to_protocol_recursive(Class p_class, Protocol *p_protocol) {
	Class current = p_class;
	while (current != nil) {
		if (class_conformsToProtocol(current, p_protocol)) {
			return true;
		}
		current = class_getSuperclass(current);
	}
	return false;
}

#pragma mark - Logging

extern os_log_t LOG_DRIVER;
// Used for dynamic tracing.
extern os_log_t LOG_INTERVALS;

/*****************/
/**** GENERIC ****/
/*****************/

// RDD::CompareOperator == VkCompareOp.
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_NEVER, MTL::CompareFunctionNever));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_LESS, MTL::CompareFunctionLess));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_EQUAL, MTL::CompareFunctionEqual));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_LESS_OR_EQUAL, MTL::CompareFunctionLessEqual));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_GREATER, MTL::CompareFunctionGreater));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_NOT_EQUAL, MTL::CompareFunctionNotEqual));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_GREATER_OR_EQUAL, MTL::CompareFunctionGreaterEqual));
static_assert(ENUM_MEMBERS_EQUAL(RDD::COMPARE_OP_ALWAYS, MTL::CompareFunctionAlways));

/*****************/
/**** BUFFERS ****/
/*****************/

RDD::BufferID RenderingDeviceDriverMetal::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	const uint64_t original_size = p_size;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		p_size = round_up_to_alignment(p_size, 16u) * _frame_count;
	}

	MTL::ResourceOptions options = 0;
	switch (p_allocation_type) {
		case MEMORY_ALLOCATION_TYPE_CPU:
			options = base_hazard_tracking | MTL::ResourceStorageModeShared;
			break;
		case MEMORY_ALLOCATION_TYPE_GPU:
			if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
				options = MTL::ResourceHazardTrackingModeUntracked | MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined;
			} else {
				options = base_hazard_tracking | MTL::ResourceStorageModePrivate;
			}
			break;
		case MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE:
			options = base_hazard_tracking | MTL::ResourceStorageModeShared;
			break;
	}

	MetalBuffer buffer = allocator->new_buffer(p_size, options);
	ERR_FAIL_NULL_V_MSG(buffer.buffer.get(), BufferID(), "Can't create buffer of size: " + itos(p_size));

	BufferInfo *buf_info;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		static_assert(sizeof(MetalBufferDynamicInfo) <= sizeof(VersatileResource));
		MetalBufferDynamicInfo *dyn_buffer = VersatileResource::allocate<MetalBufferDynamicInfo>(resources_allocator);
		buf_info = dyn_buffer;
#ifdef DEBUG_ENABLED
		dyn_buffer->last_frame_mapped = p_frames_drawn - 1ul;
#endif
		dyn_buffer->set_frame_index(0u);
		dyn_buffer->size_bytes = round_up_to_alignment(original_size, 16u);
	} else {
		buf_info = VersatileResource::allocate<BufferInfo>(resources_allocator);
	}
	*static_cast<MetalBuffer *>(buf_info) = buffer;
	buf_info->logical_size = original_size;
	buf_info->gpu_address = 0;
	if (device_properties && device_properties->features.supports_gpu_address) {
		if (__builtin_available(macOS 13.0, iOS 16.0, tvOS 16.0, *)) {
			buf_info->gpu_address = buffer.buffer.get()->gpuAddress();
		}
	}

	return BufferID(buf_info);
}

bool RenderingDeviceDriverMetal::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	// Nothing to do.
	return true;
}

void RenderingDeviceDriverMetal::buffer_free(BufferID p_buffer) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	if (!buf_info) {
		return;
	}
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());

	allocator->free_buffer(*buf_info);

	if (buf_info->is_dynamic()) {
		VersatileResource::free(resources_allocator, (MetalBufferDynamicInfo *)buf_info);
	} else {
		VersatileResource::free(resources_allocator, buf_info);
	}
}

uint64_t RenderingDeviceDriverMetal::buffer_get_allocation_size(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	return buf_info->buffer.get()->allocatedSize();
}

uint8_t *RenderingDeviceDriverMetal::buffer_map(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	ERR_FAIL_COND_V_MSG(buf_info->buffer.get()->storageMode() != MTL::StorageModeShared, nullptr, "Unable to map private buffers");
	return (uint8_t *)buf_info->buffer.get()->contents();
}

void RenderingDeviceDriverMetal::buffer_unmap(BufferID p_buffer) {
	// Nothing to do.
}

uint8_t *RenderingDeviceDriverMetal::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	MetalBufferDynamicInfo *buf_info = (MetalBufferDynamicInfo *)p_buffer.id;
	ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), nullptr, "Buffer must have BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT. Use buffer_map() instead.");
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V_MSG(buf_info->last_frame_mapped == p_frames_drawn, nullptr, "Buffers with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT must only be mapped once per frame. Otherwise there could be race conditions with the GPU. Amalgamate all data uploading into one map(), use an extra buffer or remove the bit.");
	buf_info->last_frame_mapped = p_frames_drawn;
#endif
	return (uint8_t *)buf_info->buffer.get()->contents() + buf_info->next_frame_index(_frame_count) * buf_info->size_bytes;
}

uint64_t RenderingDeviceDriverMetal::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	uint64_t mask = 0u;
	uint64_t shift = 0u;

	for (const BufferID &buf : p_buffers) {
		const BufferInfo *buf_info = (const BufferInfo *)buf.id;
		if (!buf_info->is_dynamic()) {
			continue;
		}
		mask |= buf_info->frame_index() << shift;
		// We can encode the frame index in 2 bits since frame_count won't be > 4.
		shift += 2UL;
	}

	return mask;
}

uint64_t RenderingDeviceDriverMetal::buffer_get_device_address(BufferID p_buffer) {
	if (__builtin_available(iOS 16.0, macOS 13.0, *)) {
		const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
		return buf_info->gpu_address ? buf_info->gpu_address : buf_info->buffer.get()->gpuAddress();
	} else {
#if DEV_ENABLED
		WARN_PRINT_ONCE("buffer_get_device_address is not supported on this OS version.");
#endif
		return 0;
	}
}

#pragma mark - Texture

#pragma mark - Format Conversions

static const MTL::TextureType TEXTURE_TYPE[RDD::TEXTURE_TYPE_MAX] = {
	MTL::TextureType1D,
	MTL::TextureType2D,
	MTL::TextureType3D,
	MTL::TextureTypeCube,
	MTL::TextureType1DArray,
	MTL::TextureType2DArray,
	MTL::TextureTypeCubeArray,
};

bool RenderingDeviceDriverMetal::is_valid_linear(const TextureFormat &p_format) const {
	MTLFormatType ft = pixel_formats->getFormatType(p_format.format);

	return p_format.texture_type == TEXTURE_TYPE_2D // Linear textures must be 2D textures.
			&& ft != MTLFormatType::DepthStencil && ft != MTLFormatType::Compressed // Linear textures must not be depth/stencil or compressed formats.)
			&& p_format.mipmaps == 1 // Linear textures must have 1 mipmap level.
			&& p_format.array_layers == 1 // Linear textures must have 1 array layer.
			&& p_format.samples == TEXTURE_SAMPLES_1; // Linear textures must have 1 sample.
}

NS::SharedPtr<MTL::TextureDescriptor> RenderingDeviceDriverMetal::_depth_allocation_descriptor(uint32_t p_width, uint32_t p_height) const {
	NS::SharedPtr<MTL::TextureDescriptor> desc = NS::TransferPtr(MTL::TextureDescriptor::alloc()->init());
	desc->setTextureType(MTL::TextureType2D);
	desc->setPixelFormat((MTL::PixelFormat)pixel_formats->getMTLPixelFormat(DATA_FORMAT_D32_SFLOAT));
	desc->setWidth(p_width);
	desc->setHeight(p_height);
	desc->setDepth(1);
	desc->setMipmapLevelCount(1);
	desc->setResourceOptions(base_hazard_tracking | MTL::ResourceCPUCacheModeDefaultCache | MTL::ResourceStorageModePrivate);
	desc->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
	return desc;
}

Error RenderingDeviceDriverMetal::depth_allocation_quote(uint32_t p_width, uint32_t p_height, DepthAllocationQuote &r_quote) {
	r_quote = {};
	// Match the original RD texture-create limit before descriptor construction
	// or a native size query; oversized descriptors are not native probes.
	const uint64_t max_size = limit_get(LIMIT_MAX_TEXTURE_SIZE_2D);
	if (!p_width || !p_height || p_width > max_size || p_height > max_size) {
		return ERR_INVALID_PARAMETER;
	}
	if (!allocator || !pixel_formats ||
			!flags::any(pixel_formats->getCapabilities((MTL::PixelFormat)pixel_formats->getMTLPixelFormat(DATA_FORMAT_D32_SFLOAT)), kMTLFmtCapsDSAtt)) {
		return ERR_UNAVAILABLE;
	}
	const auto desc = _depth_allocation_descriptor(p_width, p_height);
	MetalAllocator::TextureAllocationQuote quote;
	if (!allocator->texture_allocation_quote(desc.get(), quote)) {
		return ERR_UNAVAILABLE;
	}
	r_quote.policy = quote.dedicated ? DepthAllocationQuote::Policy::MetalHeapDedicated : DepthAllocationQuote::Policy::MetalHeapPool;
	r_quote.native_requirement = quote.native_requirement;
	r_quote.owner_reservation = quote.owner_reservation;
	r_quote.alignment = quote.alignment;
	return OK;
}

RDD::TextureID RenderingDeviceDriverMetal::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	NS::SharedPtr<MTL::TextureDescriptor> desc = NS::TransferPtr(MTL::TextureDescriptor::alloc()->init());
	desc->setTextureType(TEXTURE_TYPE[p_format.texture_type]);

	PixelFormats &formats = *pixel_formats;
	desc->setPixelFormat((MTL::PixelFormat)formats.getMTLPixelFormat(p_format.format));
	MTLFmtCaps format_caps = formats.getCapabilities(desc->pixelFormat());

	desc->setWidth(p_format.width);
	desc->setHeight(p_format.height);
	desc->setDepth(p_format.depth);
	desc->setMipmapLevelCount(p_format.mipmaps);

	if (p_format.texture_type == TEXTURE_TYPE_1D_ARRAY ||
			p_format.texture_type == TEXTURE_TYPE_2D_ARRAY) {
		desc->setArrayLength(p_format.array_layers);
	} else if (p_format.texture_type == TEXTURE_TYPE_CUBE_ARRAY) {
		desc->setArrayLength(p_format.array_layers / 6);
	}

	// TODO(sgc): Evaluate lossy texture support (perhaps as a project option?)
	//  https://developer.apple.com/videos/play/tech-talks/10876?time=459
	// desc->setCompressionType(MTL::TextureCompressionTypeLossy);

	if (p_format.samples > TEXTURE_SAMPLES_1) {
		ERR_FAIL_COND_V_MSG(texture_get_nearest_supported_samples(p_format) != p_format.samples, TextureID(), "Unsupported sample count.");

		switch (p_format.texture_type) {
			case TEXTURE_TYPE_2D:
				desc->setTextureType(MTL::TextureType2DMultisample);
				break;
			case TEXTURE_TYPE_2D_ARRAY:
				desc->setTextureType(MTL::TextureType2DMultisampleArray);
				break;
			default:
				ERR_FAIL_V_MSG(TextureID(), "Multisample textures must be 2D or 2D array.");
		}
		desc->setSampleCount(TEXTURE_SAMPLES_COUNT[p_format.samples]);
		if (p_format.mipmaps > 1) {
			// For a buffer-backed or multi-sample texture, the value must be 1.
			WARN_PRINT("mipmaps == 1 for multi-sample textures");
			desc->setMipmapLevelCount(1);
		}
	}

	static const MTL::TextureSwizzle COMPONENT_SWIZZLE[TEXTURE_SWIZZLE_MAX] = {
		static_cast<MTL::TextureSwizzle>(255), // IDENTITY
		MTL::TextureSwizzleZero,
		MTL::TextureSwizzleOne,
		MTL::TextureSwizzleRed,
		MTL::TextureSwizzleGreen,
		MTL::TextureSwizzleBlue,
		MTL::TextureSwizzleAlpha,
	};

	MTL::TextureSwizzleChannels swizzle = MTL::TextureSwizzleChannels::Make(
			p_view.swizzle_r != TEXTURE_SWIZZLE_IDENTITY ? COMPONENT_SWIZZLE[p_view.swizzle_r] : MTL::TextureSwizzleRed,
			p_view.swizzle_g != TEXTURE_SWIZZLE_IDENTITY ? COMPONENT_SWIZZLE[p_view.swizzle_g] : MTL::TextureSwizzleGreen,
			p_view.swizzle_b != TEXTURE_SWIZZLE_IDENTITY ? COMPONENT_SWIZZLE[p_view.swizzle_b] : MTL::TextureSwizzleBlue,
			p_view.swizzle_a != TEXTURE_SWIZZLE_IDENTITY ? COMPONENT_SWIZZLE[p_view.swizzle_a] : MTL::TextureSwizzleAlpha);

	// Represents a swizzle operation that is a no-op.
	static MTL::TextureSwizzleChannels IDENTITY_SWIZZLE = MTL::TextureSwizzleChannels::Default();

	bool no_swizzle = memcmp(&IDENTITY_SWIZZLE, &swizzle, sizeof(MTL::TextureSwizzleChannels)) == 0;
	if (!no_swizzle) {
		desc->setSwizzle(swizzle);
	}

	// Usage.

	MTL::ResourceOptions options = 0;
	bool is_linear = false;
	bool is_memoryless = false;
#if defined(VISIONOS_ENABLED)
	const bool supports_memoryless = true;
#else
	const bool supports_memoryless = device->supportsFamily(MTL::GPUFamilyApple2);
#endif
	const bool fbfetch_enabled = OS::get_singleton() == nullptr || OS::get_singleton()->get_environment("GODOT_MTL_DISABLE_FBFETCH") != "1";
	const bool external_non_tile_usage = flags::any(p_format.usage_bits,
			TEXTURE_USAGE_SAMPLING_BIT | TEXTURE_USAGE_STORAGE_BIT | TEXTURE_USAGE_STORAGE_ATOMIC_BIT |
					TEXTURE_USAGE_CPU_READ_BIT | TEXTURE_USAGE_CAN_COPY_FROM_BIT | TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT);
	const bool input_without_fbfetch = (p_format.usage_bits & TEXTURE_USAGE_INPUT_ATTACHMENT_BIT) && !fbfetch_enabled;
	if (supports_memoryless && (p_format.usage_bits & TEXTURE_USAGE_TRANSIENT_BIT) && !external_non_tile_usage && !input_without_fbfetch) {
		options = base_hazard_tracking;
		is_memoryless = true;
	} else {
		options = base_hazard_tracking | MTL::ResourceCPUCacheModeDefaultCache;
		if (p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT) {
			options |= MTL::ResourceStorageModeShared;
			// The user has indicated they want to read from the texture on the CPU,
			// so we'll see if we can use a linear format.
			// A linear format is a texture that is backed by a buffer,
			// which allows for CPU access to the texture data via a pointer.
			is_linear = is_valid_linear(p_format);
		} else {
			options |= MTL::ResourceStorageModePrivate;
		}
	}
	desc->setResourceOptions(options);
	if (is_memoryless) {
		// The bundled metal-cpp aliases ResourceStorageModeMemoryless to Private.
		// Set the typed property last so the combined options cannot overwrite it.
		desc->setStorageMode(MTL::StorageModeMemoryless);
	}

	MTL::TextureUsage usage = desc->usage();
	if (p_format.usage_bits & TEXTURE_USAGE_SAMPLING_BIT) {
		usage |= MTL::TextureUsageShaderRead;
	}

	if (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) {
		usage |= MTL::TextureUsageShaderWrite;
	}

	bool can_be_attachment = flags::any(format_caps, (kMTLFmtCapsColorAtt | kMTLFmtCapsDSAtt));

	if (flags::any(p_format.usage_bits, TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
			can_be_attachment) {
		usage |= MTL::TextureUsageRenderTarget;
	}

	if ((p_format.usage_bits & TEXTURE_USAGE_INPUT_ATTACHMENT_BIT) && !is_memoryless) {
		usage |= MTL::TextureUsageShaderRead;
	}

	if (p_format.usage_bits & TEXTURE_USAGE_STORAGE_ATOMIC_BIT) {
		ERR_FAIL_COND_V_MSG((format_caps & kMTLFmtCapsAtomic) == 0, RDD::TextureID(), "Atomic operations on this texture format are not supported.");
		ERR_FAIL_COND_V_MSG(!device_properties->features.supports_native_image_atomics, RDD::TextureID(), "Atomic operations on textures are not supported on this OS version. Check SUPPORTS_IMAGE_ATOMIC_32_BIT.");
		// If supports_native_image_atomics is true, this condition should always succeed, as it is set the same.
		if (__builtin_available(macOS 14.0, iOS 17.0, tvOS 17.0, *)) {
			usage |= MTL::TextureUsageShaderAtomic;
		}
	}

	if (p_format.usage_bits & TEXTURE_USAGE_VRS_ATTACHMENT_BIT) {
		ERR_FAIL_V_MSG(RDD::TextureID(), "unsupported: TEXTURE_USAGE_VRS_ATTACHMENT_BIT");
	}

	if (flags::any(p_format.usage_bits, TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT) &&
			can_be_attachment && no_swizzle) {
		// Per MoltenVK, can be cleared as a render attachment.
		usage |= MTL::TextureUsageRenderTarget;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_FROM_BIT) {
		// Covered by blits.
	}

	// Create texture views with a different component layout.
	if (!p_format.shareable_formats.is_empty()) {
		usage |= MTL::TextureUsagePixelFormatView;
	}

	desc->setUsage(usage);

	// Quote and actual creation use the same original standalone D32 recipe.
	// All other descriptors retain the general construction above.
	if (p_format.texture_type == TEXTURE_TYPE_2D && p_format.format == DATA_FORMAT_D32_SFLOAT &&
			p_format.depth == 1 && p_format.array_layers == 1 && p_format.mipmaps == 1 && p_format.samples == TEXTURE_SAMPLES_1 &&
			p_format.usage_bits == (TEXTURE_USAGE_SAMPLING_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && p_format.shareable_formats.is_empty() && no_swizzle && can_be_attachment) {
		desc = _depth_allocation_descriptor(p_format.width, p_format.height);
	}

	// Allocate memory.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	if (is_linear) {
		// Linear textures are restricted to 2D textures, a single mipmap level and a single array layer.
		MTL::PixelFormat pixel_format = desc->pixelFormat();
		size_t row_alignment = get_texel_buffer_alignment_for_format(p_format.format);
		size_t bytes_per_row = formats.getBytesPerRow(pixel_format, p_format.width);
		bytes_per_row = round_up_to_alignment(bytes_per_row, row_alignment);
		size_t bytes_per_layer = formats.getBytesPerLayer(pixel_format, bytes_per_row, p_format.height);
		size_t byte_count = bytes_per_layer * p_format.depth * p_format.array_layers;

		tex_info->linear_backing = allocator->new_buffer(byte_count, options);
		if (tex_info->linear_backing.buffer) {
			tex_info->texture = NS::TransferPtr(tex_info->linear_backing.buffer->newTexture(desc.get(), 0, bytes_per_row));
		}
	} else {
		*static_cast<MetalTexture *>(tex_info) = allocator->new_texture(desc.get());
	}
	if (!tex_info->texture) {
		allocator->free_buffer(tex_info->linear_backing);
		VersatileResource::free(resources_allocator, tex_info);
		ERR_FAIL_V_MSG(TextureID(), "Unable to create texture.");
	}

	return TextureID(tex_info);
}

NS::SharedPtr<MTL::TextureDescriptor> RenderingDeviceDriverMetal::_build_aliased_texture_descriptor(const TextureFormat &p_format, const TextureView &p_view) const {
	if (!p_format.shareable_formats.is_empty() || (p_format.usage_bits & (TEXTURE_USAGE_CPU_READ_BIT | TEXTURE_USAGE_TRANSIENT_BIT | TEXTURE_USAGE_VRS_ATTACHMENT_BIT))) {
		return NS::SharedPtr<MTL::TextureDescriptor>();
	}
	NS::SharedPtr<MTL::TextureDescriptor> desc = NS::TransferPtr(MTL::TextureDescriptor::alloc()->init());
	desc->setTextureType(TEXTURE_TYPE[p_format.texture_type]);
	PixelFormats &formats = *pixel_formats;
	desc->setPixelFormat((MTL::PixelFormat)formats.getMTLPixelFormat(p_format.format));
	MTLFmtCaps format_caps = formats.getCapabilities(desc->pixelFormat());
	desc->setWidth(p_format.width);
	desc->setHeight(p_format.height);
	desc->setDepth(p_format.depth);
	desc->setMipmapLevelCount(p_format.mipmaps);
	if (p_format.texture_type == TEXTURE_TYPE_1D_ARRAY || p_format.texture_type == TEXTURE_TYPE_2D_ARRAY) {
		desc->setArrayLength(p_format.array_layers);
	} else if (p_format.texture_type == TEXTURE_TYPE_CUBE_ARRAY) {
		desc->setArrayLength(p_format.array_layers / 6);
	}
	if (p_format.samples > TEXTURE_SAMPLES_1) {
		return NS::SharedPtr<MTL::TextureDescriptor>();
	}
	MTL::ResourceOptions options = base_hazard_tracking | MTL::ResourceCPUCacheModeDefaultCache | MTL::ResourceStorageModePrivate;
	desc->setResourceOptions(options);

	MTL::TextureUsage usage = MTL::TextureUsageUnknown;
	if (p_format.usage_bits & TEXTURE_USAGE_SAMPLING_BIT) {
		usage |= MTL::TextureUsageShaderRead;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) {
		usage |= MTL::TextureUsageShaderWrite;
	}
	bool can_be_attachment = flags::any(format_caps, (kMTLFmtCapsColorAtt | kMTLFmtCapsDSAtt));
	if (flags::any(p_format.usage_bits, TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT) && can_be_attachment) {
		usage |= MTL::TextureUsageRenderTarget;
	}
	if (p_format.usage_bits & TEXTURE_USAGE_INPUT_ATTACHMENT_BIT) {
		usage |= MTL::TextureUsageShaderRead;
	}
	desc->setUsage(usage);
	return desc;
}

bool RenderingDeviceDriverMetal::texture_get_aliasing_requirements(const TextureFormat &p_format, uint64_t &r_size, uint64_t &r_alignment, uint32_t &r_memory_type_bits) {
	NS::SharedPtr<MTL::TextureDescriptor> desc = _build_aliased_texture_descriptor(p_format, TextureView());
	if (!desc) {
		return false;
	}
	MTL::SizeAndAlign sa = device->heapTextureSizeAndAlign(desc.get());
	if (sa.size == 0) {
		return false;
	}
	r_size = uint64_t(sa.size);
	r_alignment = MAX(uint64_t(sa.align), uint64_t(1));
	r_memory_type_bits = 1u;
	return true;
}

RDD::AliasingPoolID RenderingDeviceDriverMetal::aliasing_pool_create(uint64_t p_size, uint32_t p_memory_type_bits) {
	if (p_size == 0) {
		return AliasingPoolID();
	}
	MTL::Heap *heap = allocator->create_aliasing_heap(p_size, sync_mode == HazardTracking);
	if (!heap) {
		return AliasingPoolID();
	}
	if (main_residency_set) {
		main_residency_set->addAllocation(heap);
		main_residency_set->commit();
	}
	AliasingPoolInfo *pool_info = memnew(AliasingPoolInfo);
	pool_info->heap = heap;
	pool_info->size = uint64_t(heap->size());
	return AliasingPoolID(pool_info);
}

void RenderingDeviceDriverMetal::aliasing_pool_free(AliasingPoolID p_pool) {
	AliasingPoolInfo *pool_info = (AliasingPoolInfo *)p_pool.id;
	if (!pool_info) {
		return;
	}
	if (pool_info->heap) {
		if (main_residency_set) {
			main_residency_set->removeAllocation(pool_info->heap);
			main_residency_set->commit();
		}
		allocator->free_aliasing_heap(pool_info->heap);
	}
	memdelete(pool_info);
}

uint64_t RenderingDeviceDriverMetal::aliasing_pool_get_size(AliasingPoolID p_pool) {
	const AliasingPoolInfo *pool_info = (const AliasingPoolInfo *)p_pool.id;
	return pool_info ? pool_info->size : 0;
}

RDD::TextureID RenderingDeviceDriverMetal::texture_create_aliased(const TextureFormat &p_format, const TextureView &p_view, AliasingPoolID p_pool, uint64_t p_offset) {
	const AliasingPoolInfo *pool_info = (const AliasingPoolInfo *)p_pool.id;
	if (!pool_info || !pool_info->heap) {
		return TextureID();
	}
	NS::SharedPtr<MTL::TextureDescriptor> desc = _build_aliased_texture_descriptor(p_format, p_view);
	if (!desc) {
		return TextureID();
	}
	MTL::Texture *mtl_tex = pool_info->heap->newTexture(desc.get(), p_offset);
	if (!mtl_tex) {
		return TextureID();
	}
	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->texture = NS::TransferPtr(mtl_tex);
	tex_info->is_aliased = true;
	return TextureID(tex_info);
}

RDD::TextureSamples RenderingDeviceDriverMetal::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	SampleCount supported = (*device_properties).find_nearest_supported_sample_count(p_format.samples);
	return TextureSamples(Math::get_shift_from_power_of_2((uint32_t)supported));
}

RDD::TextureID RenderingDeviceDriverMetal::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	MTL::Texture *res = reinterpret_cast<MTL::Texture *>(p_native_texture);

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);

	id native_obj = (id)(void *)p_native_texture;
	if (class_conforms_to_protocol_recursive(object_getClass(native_obj), objc_getProtocol("MTLRasterizationRateMap"))) {
		// A rate map is not a texture. Do not create a view, track residency, or set a label.
		tex_info->rasterization_rate_map = true;
		tex_info->texture = NS::RetainPtr(reinterpret_cast<MTL::Texture *>(p_native_texture));
		return TextureID(tex_info);
	}

	tex_info->imported = true;

	// If the requested format is different, we need to create a view.
	MTL::PixelFormat format = (MTL::PixelFormat)pixel_formats->getMTLPixelFormat(p_format);
	if (res->pixelFormat() != format) {
		MTL::TextureSwizzleChannels swizzle = MTL::TextureSwizzleChannels::Default();
		MTL::Texture *view = res->newTextureView(format, res->textureType(), NS::Range::Make(0, res->mipmapLevelCount()), NS::Range::Make(0, p_array_layers), swizzle);
		if (view == nullptr) {
			VersatileResource::free(resources_allocator, tex_info);
			ERR_FAIL_V_MSG(TextureID(), "Unable to create texture view.");
		}
		tex_info->texture = NS::TransferPtr(view);
	} else {
		tex_info->texture = NS::RetainPtr(res);
	}

	{
		MutexLock lock(imported_textures_mutex);
		imported_textures.push_back(tex_info->texture.get());
		imported_textures_count.store(imported_textures.size(), std::memory_order_release);
	}

	if (main_residency_set) {
		main_residency_set->addAllocation(tex_info->texture.get());
		main_residency_set->commit();
	}

	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverMetal::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	TextureInfo *src_info = (TextureInfo *)p_original_texture.id;
	ERR_FAIL_COND_V_MSG(src_info->rasterization_rate_map, TextureID(), "Cannot create a shared texture from a rasterization rate map.");

	MTL::Texture *src_texture = src_info->texture.get();

	NS::UInteger slices = src_texture->arrayLength();
	if (src_texture->textureType() == MTL::TextureTypeCube) {
		// Metal expects Cube textures to have a slice count of 6.
		slices = 6;
	} else if (src_texture->textureType() == MTL::TextureTypeCubeArray) {
		// Metal expects Cube Array textures to have 6 slices per layer.
		slices *= 6;
	}

#if DEV_ENABLED
	if (src_texture->sampleCount() > 1) {
		// TODO(sgc): is it ok to create a shared texture from a multi-sample texture?
		WARN_PRINT("Is it safe to create a shared texture from multi-sample texture?");
	}
#endif

	MTL::PixelFormat format = (MTL::PixelFormat)pixel_formats->getMTLPixelFormat(p_view.format);

	static const MTL::TextureSwizzle component_swizzle[TEXTURE_SWIZZLE_MAX] = {
		static_cast<MTL::TextureSwizzle>(255), // IDENTITY
		MTL::TextureSwizzleZero,
		MTL::TextureSwizzleOne,
		MTL::TextureSwizzleRed,
		MTL::TextureSwizzleGreen,
		MTL::TextureSwizzleBlue,
		MTL::TextureSwizzleAlpha,
	};

#define SWIZZLE(C, CHAN) (p_view.swizzle_##C != TEXTURE_SWIZZLE_IDENTITY ? component_swizzle[p_view.swizzle_##C] : MTL::TextureSwizzle##CHAN)
	MTL::TextureSwizzleChannels swizzle = MTL::TextureSwizzleChannels::Make(SWIZZLE(r, Red), SWIZZLE(g, Green), SWIZZLE(b, Blue), SWIZZLE(a, Alpha));
#undef SWIZZLE
	MTL::Texture *obj = src_texture->newTextureView(format, src_texture->textureType(), NS::Range::Make(0, src_texture->mipmapLevelCount()), NS::Range::Make(0, slices), swizzle);
	ERR_FAIL_NULL_V_MSG(obj, TextureID(), "Unable to create shared texture");

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->texture = NS::TransferPtr(obj);
	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverMetal::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	TextureInfo *src_info = (TextureInfo *)p_original_texture.id;
	ERR_FAIL_COND_V_MSG(src_info->rasterization_rate_map, TextureID(), "Cannot create a shared texture from a rasterization rate map.");

	MTL::Texture *src_texture = src_info->texture.get();

	static const MTL::TextureType VIEW_TYPES[] = {
		MTL::TextureType1D, // MTLTextureType1D
		MTL::TextureType1D, // MTLTextureType1DArray
		MTL::TextureType2D, // MTLTextureType2D
		MTL::TextureType2D, // MTLTextureType2DArray
		MTL::TextureType2D, // MTLTextureType2DMultisample
		MTL::TextureType2D, // MTLTextureTypeCube
		MTL::TextureType2D, // MTLTextureTypeCubeArray
		MTL::TextureType2D, // MTLTextureType3D
		MTL::TextureType2D, // MTLTextureType2DMultisampleArray
	};

	MTL::TextureType textureType = VIEW_TYPES[src_texture->textureType()];
	switch (p_slice_type) {
		case TEXTURE_SLICE_2D: {
			textureType = MTL::TextureType2D;
		} break;
		case TEXTURE_SLICE_3D: {
			textureType = MTL::TextureType3D;
		} break;
		case TEXTURE_SLICE_CUBEMAP: {
			textureType = MTL::TextureTypeCube;
		} break;
		case TEXTURE_SLICE_2D_ARRAY: {
			textureType = MTL::TextureType2DArray;
		} break;
		case TEXTURE_SLICE_MAX: {
			ERR_FAIL_V_MSG(TextureID(), "Invalid texture slice type");
		} break;
	}

	MTL::PixelFormat format = (MTL::PixelFormat)pixel_formats->getMTLPixelFormat(p_view.format);

	static const MTL::TextureSwizzle component_swizzle[TEXTURE_SWIZZLE_MAX] = {
		static_cast<MTL::TextureSwizzle>(255), // IDENTITY
		MTL::TextureSwizzleZero,
		MTL::TextureSwizzleOne,
		MTL::TextureSwizzleRed,
		MTL::TextureSwizzleGreen,
		MTL::TextureSwizzleBlue,
		MTL::TextureSwizzleAlpha,
	};

#define SWIZZLE(C, CHAN) (p_view.swizzle_##C != TEXTURE_SWIZZLE_IDENTITY ? component_swizzle[p_view.swizzle_##C] : MTL::TextureSwizzle##CHAN)
	MTL::TextureSwizzleChannels swizzle = MTL::TextureSwizzleChannels::Make(SWIZZLE(r, Red), SWIZZLE(g, Green), SWIZZLE(b, Blue), SWIZZLE(a, Alpha));
#undef SWIZZLE
	MTL::Texture *obj = src_texture->newTextureView(format, textureType, NS::Range::Make(p_mipmap, p_mipmaps), NS::Range::Make(p_layer, p_layers), swizzle);
	ERR_FAIL_NULL_V_MSG(obj, TextureID(), "Unable to create shared texture");

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->texture = NS::TransferPtr(obj);
	return TextureID(tex_info);
}

void RenderingDeviceDriverMetal::texture_free(TextureID p_texture) {
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->imported) {
		MutexLock lock(imported_textures_mutex);
		imported_textures.erase(tex_info->texture.get());
		imported_textures_count.store(imported_textures.size(), std::memory_order_release);

		if (main_residency_set) {
			main_residency_set->removeAllocation(tex_info->texture.get());
			main_residency_set->commit();
		}
	}
	if (tex_info->is_aliased) {
		tex_info->texture.reset();
	} else {
		allocator->free_texture(*tex_info);
		allocator->free_buffer(tex_info->linear_backing);
	}
	VersatileResource::free(resources_allocator, tex_info);
}

uint64_t RenderingDeviceDriverMetal::texture_get_allocation_size(TextureID p_texture) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->rasterization_rate_map || tex_info->is_aliased || tex_info->imported || tex_info->texture.get()->parentTexture() != nullptr) {
		return 0;
	}
	return tex_info->texture.get()->allocatedSize();
}

void RenderingDeviceDriverMetal::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	ERR_FAIL_COND_MSG(tex_info->rasterization_rate_map, "Cannot get copyable layout for rasterization rate map.");

	MTL::Texture *obj = tex_info->texture.get();

	PixelFormats &pf = *pixel_formats;
	DataFormat format = pf.getDataFormat(obj->pixelFormat());

	uint32_t w = MAX(1u, obj->width() >> p_subresource.mipmap);
	uint32_t h = MAX(1u, obj->height() >> p_subresource.mipmap);
	uint32_t d = MAX(1u, obj->depth() >> p_subresource.mipmap);

	uint32_t bw = 0, bh = 0;
	get_compressed_image_format_block_dimensions(format, bw, bh);

	uint32_t sbw = 0, sbh = 0;
	*r_layout = {};
	r_layout->size = get_image_format_required_size(format, w, h, d, 1, &sbw, &sbh);
	r_layout->row_pitch = r_layout->size / ((sbh / bh) * d);
}

Vector<uint8_t> RenderingDeviceDriverMetal::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	ERR_FAIL_COND_V_MSG(tex_info->rasterization_rate_map, Vector<uint8_t>(), "Cannot get data for a rasterization rate map.");

	MTL::Texture *obj = tex_info->texture.get();
	ERR_FAIL_COND_V_MSG(obj->storageMode() != MTL::StorageModeShared, Vector<uint8_t>(), "Texture must be created with TEXTURE_USAGE_CPU_READ_BIT set.");

	MTL::Buffer *buf = obj->buffer();
	if (buf) {
		ERR_FAIL_COND_V_MSG(p_layer > 0, Vector<uint8_t>(), "A linear texture has a single layer.");
		ERR_FAIL_COND_V_MSG(obj->mipmapLevelCount() > 1, Vector<uint8_t>(), "A linear texture has a single mipmap level.");
		Vector<uint8_t> image_data;
		image_data.resize_uninitialized(buf->length());
		memcpy(image_data.ptrw(), buf->contents(), buf->length());
		return image_data;
	}

	DataFormat tex_format = pixel_formats->getDataFormat(obj->pixelFormat());
	uint32_t tex_w = obj->width();
	uint32_t tex_h = obj->height();
	uint32_t tex_d = obj->depth();
	uint32_t tex_mipmaps = obj->mipmapLevelCount();

	// Must iteratively copy the texture data to a buffer.

	uint32_t tight_mip_size = get_image_format_required_size(tex_format, tex_w, tex_h, tex_d, tex_mipmaps);

	Vector<uint8_t> image_data;
	image_data.resize(tight_mip_size);

	uint32_t pixel_size = get_image_format_pixel_size(tex_format);
	uint32_t blockw = 0, blockh = 0;
	get_compressed_image_format_block_dimensions(tex_format, blockw, blockh);

	uint8_t *dest_ptr = image_data.ptrw();

	for (uint32_t mm_i = 0; mm_i < tex_mipmaps; mm_i++) {
		uint32_t bw = STEPIFY(tex_w, blockw);
		uint32_t bh = STEPIFY(tex_h, blockh);

		uint32_t bytes_per_row = get_compressed_image_format_pixels_shifted(tex_format, bw * pixel_size);
		uint32_t bytes_per_img = bytes_per_row * bh;
		uint32_t mip_size = bytes_per_img * tex_d;

		obj->getBytes(dest_ptr, bytes_per_row, bytes_per_img, MTL::Region(0, 0, 0, bw, bh, tex_d), mm_i, p_layer);

		dest_ptr += mip_size;

		// Next mipmap level.
		tex_w = MAX(blockw, tex_w >> 1);
		tex_h = MAX(blockh, tex_h >> 1);
		tex_d = MAX(1u, tex_d >> 1);
	}

	// Ensure that the destination pointer is at the end of the image data.
	DEV_ASSERT(dest_ptr - image_data.ptr() == image_data.size());

	return image_data;
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverMetal::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	PixelFormats &pf = *pixel_formats;
	if (pf.getMTLPixelFormat(p_format) == MTL::PixelFormatInvalid) {
		return 0;
	}

	MTLFmtCaps caps = pf.getCapabilities(p_format);

	// Everything supported by default makes an all-or-nothing check easier for the caller.
	BitField<RDD::TextureUsageBits> supported = INT64_MAX;
	supported.clear_flag(TEXTURE_USAGE_VRS_ATTACHMENT_BIT); // No VRS support for Metal.

	if (!flags::any(caps, kMTLFmtCapsColorAtt)) {
		supported.clear_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	}
	if (!flags::any(caps, kMTLFmtCapsDSAtt)) {
		supported.clear_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	}
	if (!flags::any(caps, kMTLFmtCapsRead)) {
		supported.clear_flag(TEXTURE_USAGE_SAMPLING_BIT);
	}
	if (!flags::any(caps, kMTLFmtCapsAtomic)) {
		supported.clear_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
	}

	return supported;
}

bool RenderingDeviceDriverMetal::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	return true;
}

#pragma mark - Sampler

static const MTL::CompareFunction COMPARE_OPERATORS[RDD::COMPARE_OP_MAX] = {
	MTL::CompareFunctionNever,
	MTL::CompareFunctionLess,
	MTL::CompareFunctionEqual,
	MTL::CompareFunctionLessEqual,
	MTL::CompareFunctionGreater,
	MTL::CompareFunctionNotEqual,
	MTL::CompareFunctionGreaterEqual,
	MTL::CompareFunctionAlways,
};

static const MTL::StencilOperation STENCIL_OPERATIONS[RDD::STENCIL_OP_MAX] = {
	MTL::StencilOperationKeep,
	MTL::StencilOperationZero,
	MTL::StencilOperationReplace,
	MTL::StencilOperationIncrementClamp,
	MTL::StencilOperationDecrementClamp,
	MTL::StencilOperationInvert,
	MTL::StencilOperationIncrementWrap,
	MTL::StencilOperationDecrementWrap,
};

static const MTL::BlendFactor BLEND_FACTORS[RDD::BLEND_FACTOR_MAX] = {
	MTL::BlendFactorZero,
	MTL::BlendFactorOne,
	MTL::BlendFactorSourceColor,
	MTL::BlendFactorOneMinusSourceColor,
	MTL::BlendFactorDestinationColor,
	MTL::BlendFactorOneMinusDestinationColor,
	MTL::BlendFactorSourceAlpha,
	MTL::BlendFactorOneMinusSourceAlpha,
	MTL::BlendFactorDestinationAlpha,
	MTL::BlendFactorOneMinusDestinationAlpha,
	MTL::BlendFactorBlendColor,
	MTL::BlendFactorOneMinusBlendColor,
	MTL::BlendFactorBlendAlpha,
	MTL::BlendFactorOneMinusBlendAlpha,
	MTL::BlendFactorSourceAlphaSaturated,
	MTL::BlendFactorSource1Color,
	MTL::BlendFactorOneMinusSource1Color,
	MTL::BlendFactorSource1Alpha,
	MTL::BlendFactorOneMinusSource1Alpha,
};
static const MTL::BlendOperation BLEND_OPERATIONS[RDD::BLEND_OP_MAX] = {
	MTL::BlendOperationAdd,
	MTL::BlendOperationSubtract,
	MTL::BlendOperationReverseSubtract,
	MTL::BlendOperationMin,
	MTL::BlendOperationMax,
};

static const MTL::SamplerAddressMode ADDRESS_MODES[RDD::SAMPLER_REPEAT_MODE_MAX] = {
	MTL::SamplerAddressModeRepeat,
	MTL::SamplerAddressModeMirrorRepeat,
	MTL::SamplerAddressModeClampToEdge,
	MTL::SamplerAddressModeClampToBorderColor,
	MTL::SamplerAddressModeMirrorClampToEdge,
};

static const MTL::SamplerBorderColor SAMPLER_BORDER_COLORS[RDD::SAMPLER_BORDER_COLOR_MAX] = {
	MTL::SamplerBorderColorTransparentBlack,
	MTL::SamplerBorderColorTransparentBlack,
	MTL::SamplerBorderColorOpaqueBlack,
	MTL::SamplerBorderColorOpaqueBlack,
	MTL::SamplerBorderColorOpaqueWhite,
	MTL::SamplerBorderColorOpaqueWhite,
};

RDD::SamplerID RenderingDeviceDriverMetal::sampler_create(const SamplerState &p_state) {
	NS::SharedPtr<MTL::SamplerDescriptor> desc = NS::TransferPtr(MTL::SamplerDescriptor::alloc()->init());
	desc->setSupportArgumentBuffers(true);

	desc->setMagFilter(p_state.mag_filter == SAMPLER_FILTER_LINEAR ? MTL::SamplerMinMagFilterLinear : MTL::SamplerMinMagFilterNearest);
	desc->setMinFilter(p_state.min_filter == SAMPLER_FILTER_LINEAR ? MTL::SamplerMinMagFilterLinear : MTL::SamplerMinMagFilterNearest);
	desc->setMipFilter(p_state.mip_filter == SAMPLER_FILTER_LINEAR ? MTL::SamplerMipFilterLinear : MTL::SamplerMipFilterNearest);

	MTL::SamplerAddressMode address_u = ADDRESS_MODES[p_state.repeat_u];
	MTL::SamplerAddressMode address_v = ADDRESS_MODES[p_state.repeat_v];
	MTL::SamplerAddressMode address_w = ADDRESS_MODES[p_state.repeat_w];

	if (!device_properties->features.supports_border_color) {
		// Default to clamp to edge if border color is not supported.
		if (address_u == MTL::SamplerAddressModeClampToBorderColor) {
			address_u = MTL::SamplerAddressModeClampToEdge;
		}
		if (address_v == MTL::SamplerAddressModeClampToBorderColor) {
			address_v = MTL::SamplerAddressModeClampToEdge;
		}
		if (address_w == MTL::SamplerAddressModeClampToBorderColor) {
			address_w = MTL::SamplerAddressModeClampToEdge;
		}
	}

	desc->setSAddressMode(address_u);
	desc->setTAddressMode(address_v);
	desc->setRAddressMode(address_w);

	if (p_state.use_anisotropy) {
		desc->setMaxAnisotropy(p_state.anisotropy_max);
	}

	desc->setCompareFunction(COMPARE_OPERATORS[p_state.compare_op]);

	desc->setLodMinClamp(p_state.min_lod);
	desc->setLodMaxClamp(p_state.max_lod);

	if (device_properties->features.supports_border_color) {
		desc->setBorderColor(SAMPLER_BORDER_COLORS[p_state.border_color]);
	}

	desc->setNormalizedCoordinates(!p_state.unnormalized_uvw);

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000 || __IPHONE_OS_VERSION_MAX_ALLOWED >= 260000 || __TV_OS_VERSION_MAX_ALLOWED >= 260000 || __VISION_OS_VERSION_MAX_ALLOWED >= 260000
	if (p_state.lod_bias != 0.0) {
		if (__builtin_available(macOS 26.0, iOS 26.0, tvOS 26.0, visionOS 26.0, *)) {
			desc->setLodBias(p_state.lod_bias);
		}
	}
#endif

	MTL::SamplerState *obj = device->newSamplerState(desc.get());
	ERR_FAIL_NULL_V_MSG(obj, SamplerID(), "newSamplerState failed");
	return SamplerID(reinterpret_cast<uint64_t>(obj));
}

void RenderingDeviceDriverMetal::sampler_free(SamplerID p_sampler) {
	MTL::SamplerState *obj = reinterpret_cast<MTL::SamplerState *>(p_sampler.id);
	obj->release();
}

bool RenderingDeviceDriverMetal::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	switch (p_filter) {
		case SAMPLER_FILTER_NEAREST:
			return true;
		case SAMPLER_FILTER_LINEAR: {
			MTLFmtCaps caps = pixel_formats->getCapabilities(p_format);
			return flags::any(caps, kMTLFmtCapsFilter);
		}
	}
}

#pragma mark - Vertex Array

RDD::VertexFormatID RenderingDeviceDriverMetal::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	MTL::VertexDescriptor *desc = MTL::VertexDescriptor::vertexDescriptor();

	for (const VertexAttributeBindingsMap::KV &kv : p_vertex_bindings) {
		uint32_t idx = get_metal_buffer_index_for_vertex_attribute_binding(kv.key);
		MTL::VertexBufferLayoutDescriptor *ld = desc->layouts()->object(idx);
		if (kv.value.stride != 0) {
			ld->setStepFunction(kv.value.frequency == VERTEX_FREQUENCY_VERTEX ? MTL::VertexStepFunctionPerVertex : MTL::VertexStepFunctionPerInstance);
			ld->setStepRate(1);
			ld->setStride(kv.value.stride);
		} else {
			ld->setStepFunction(MTL::VertexStepFunctionConstant);
			ld->setStepRate(0);
			ld->setStride(0);
		}
		DEV_ASSERT(ld->stride() == desc->layouts()->object(idx)->stride());
	}

	for (const VertexAttribute &vf : p_vertex_attribs) {
		MTL::VertexAttributeDescriptor *attr = desc->attributes()->object(vf.location);
		attr->setFormat((MTL::VertexFormat)pixel_formats->getMTLVertexFormat(vf.format));
		attr->setOffset(vf.offset);
		uint32_t idx = get_metal_buffer_index_for_vertex_attribute_binding(vf.binding);
		attr->setBufferIndex(idx);
		if (vf.stride == 0) {
			// Constant attribute, so we must determine the stride to satisfy Metal API.
			uint32_t stride = desc->layouts()->object(idx)->stride();
			desc->layouts()->object(idx)->setStride(std::max(stride, vf.offset + pixel_formats->getBytesPerBlock(vf.format)));
		}
	}

	desc->retain();
	return VertexFormatID(reinterpret_cast<uint64_t>(desc));
}

void RenderingDeviceDriverMetal::vertex_format_free(VertexFormatID p_vertex_format) {
	{
		MutexLock lock(pipeline_state_cache_mutex);
		LocalVector<RenderPipelineCacheKey> stale_keys;
		for (const KeyValue<RenderPipelineCacheKey, RenderPipelineCacheEntry> &kv : render_pso_cache) {
			if (kv.key.vertex_format_id == p_vertex_format.id) {
				stale_keys.push_back(kv.key);
			}
		}
		for (const RenderPipelineCacheKey &key : stale_keys) {
			render_pso_cache.erase(key);
		}
		LocalVector<RenderPipelineCacheKey> stale_failed_keys;
		for (const RenderPipelineCacheKey &key : failed_render_pso_keys) {
			if (key.vertex_format_id == p_vertex_format.id) {
				stale_failed_keys.push_back(key);
			}
		}
		for (const RenderPipelineCacheKey &key : stale_failed_keys) {
			failed_render_pso_keys.erase(key);
		}
	}
	MTL::VertexDescriptor *obj = reinterpret_cast<MTL::VertexDescriptor *>(p_vertex_format.id);
	obj->release();
}

#pragma mark - Barriers

void RenderingDeviceDriverMetal::command_pipeline_barrier(
		CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<MemoryAccessBarrier> p_memory_barriers,
		VectorView<BufferBarrier> p_buffer_barriers,
		VectorView<TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	MDCommandBufferBase *obj = (MDCommandBufferBase *)(p_cmd_buffer.id);
	obj->pipeline_barrier(p_src_stages, p_dst_stages, p_memory_barriers, p_buffer_barriers, p_texture_barriers, p_acceleration_structure_barriers);
}

#pragma mark - Queues

RDD::CommandQueueFamilyID RenderingDeviceDriverMetal::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_GRAPHICS_BIT) || (p_surface != 0)) {
		return CommandQueueFamilyID(COMMAND_QUEUE_FAMILY_GRAPHICS_BIT);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_COMPUTE_BIT)) {
		return CommandQueueFamilyID(COMMAND_QUEUE_FAMILY_COMPUTE_BIT);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_TRANSFER_BIT)) {
		return CommandQueueFamilyID(COMMAND_QUEUE_FAMILY_TRANSFER_BIT);
	} else {
		return CommandQueueFamilyID();
	}
}

#pragma mark - Command Buffers

bool RenderingDeviceDriverMetal::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *obj = (MDCommandBufferBase *)(p_cmd_buffer.id);
	obj->begin();
	return true;
}

bool RenderingDeviceDriverMetal::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	ERR_FAIL_V_MSG(false, "not implemented");
}

void RenderingDeviceDriverMetal::command_buffer_end(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *obj = (MDCommandBufferBase *)(p_cmd_buffer.id);
	obj->end();
}

void RenderingDeviceDriverMetal::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	ERR_FAIL_MSG("not implemented");
}

#pragma mark - Swap Chain

void RenderingDeviceDriverMetal::_swap_chain_release(SwapChain *p_swap_chain) {
	_swap_chain_release_buffers(p_swap_chain);

	if (p_swap_chain->render_pass.id != 0) {
		render_pass_free(p_swap_chain->render_pass);
		p_swap_chain->render_pass = RenderPassID();
	}
}

void RenderingDeviceDriverMetal::_swap_chain_release_buffers(SwapChain *p_swap_chain) {
}

RDD::SwapChainID RenderingDeviceDriverMetal::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	const RenderingContextDriverMetal::Surface *surface = (RenderingContextDriverMetal::Surface *)(p_surface);
	if (sync_mode != HazardTracking) {
		if (__builtin_available(macOS 26.0, iOS 26.0, tvOS 26.0, visionOS 26.0, *)) {
			add_residency_set_to_main_queue(surface->get_residency_set());
		}
	}

	SwapChain *swap_chain = memnew(SwapChain);
	swap_chain->surface = p_surface;
	return SwapChainID(swap_chain);
}

RDD::RenderPassID RenderingDeviceDriverMetal::_swap_chain_create_render_pass(RDD::DataFormat p_format) {
	// Create the render pass that will be used to draw to the swap chain's framebuffers.
	RDD::Attachment attachment;
	attachment.format = p_format;
	attachment.samples = RDD::TEXTURE_SAMPLES_1;
	attachment.load_op = RDD::ATTACHMENT_LOAD_OP_CLEAR;
	attachment.store_op = RDD::ATTACHMENT_STORE_OP_STORE;

	RDD::Subpass subpass;
	RDD::AttachmentReference color_ref;
	color_ref.attachment = 0;
	color_ref.aspect.set_flag(RDD::TEXTURE_ASPECT_COLOR_BIT);
	subpass.color_references.push_back(color_ref);

	return render_pass_create(attachment, subpass, {}, 1, RDD::AttachmentReference());
}

Error RenderingDeviceDriverMetal::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	DEV_ASSERT(p_cmd_queue.id != 0);
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	RenderingContextDriverMetal::Surface *surface = (RenderingContextDriverMetal::Surface *)(swap_chain->surface);

	DataFormat new_data_format = DATA_FORMAT_MAX;
	ColorSpace new_color_space = COLOR_SPACE_MAX;
	RETURN_IF_ERROR(surface->resize(p_desired_framebuffer_count, new_data_format, new_color_space));

	if (new_data_format != swap_chain->data_format) {
		_swap_chain_release(swap_chain);
		swap_chain->render_pass = _swap_chain_create_render_pass(new_data_format);
		if (!swap_chain->render_pass) {
			return ERR_INVALID_DATA;
		}
	}

	swap_chain->data_format = new_data_format;
	swap_chain->color_space = new_color_space;

	// Once everything's been created correctly, indicate the surface no longer needs to be resized.
	context_driver->surface_set_needs_resize(swap_chain->surface, false);

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverMetal::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	DEV_ASSERT(p_cmd_queue.id != 0);
	DEV_ASSERT(p_swap_chain.id != 0);

	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	if (context_driver->surface_get_needs_resize(swap_chain->surface)) {
		r_resize_required = true;
		return FramebufferID();
	}

	RenderingContextDriverMetal::Surface *metal_surface = (RenderingContextDriverMetal::Surface *)(swap_chain->surface);
	return metal_surface->acquire_next_frame_buffer();
}

RDD::RenderPassID RenderingDeviceDriverMetal::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->render_pass;
}

RDD::DataFormat RenderingDeviceDriverMetal::swap_chain_get_format(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->data_format;
}

RDD::ColorSpace RenderingDeviceDriverMetal::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->color_space;
}

bool RenderingDeviceDriverMetal::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	// Our minimum supported version of metal requires support for EDR.
	return true;
}

void RenderingDeviceDriverMetal::swap_chain_set_max_fps(SwapChainID p_swap_chain, int p_max_fps) {
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	RenderingContextDriverMetal::Surface *metal_surface = (RenderingContextDriverMetal::Surface *)(swap_chain->surface);
	metal_surface->set_max_fps(p_max_fps);
}

void RenderingDeviceDriverMetal::swap_chain_free(SwapChainID p_swap_chain) {
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	if (sync_mode != HazardTracking) {
		if (__builtin_available(macOS 26.0, iOS 26.0, tvOS 26.0, visionOS 26.0, *)) {
			RenderingContextDriverMetal::Surface *surface = (RenderingContextDriverMetal::Surface *)(swap_chain->surface);
			remove_residency_set_to_main_queue(surface->get_residency_set());
		}
	}
	_swap_chain_release(swap_chain);
	memdelete(swap_chain);
}

#pragma mark - Frame buffer

RDD::FramebufferID RenderingDeviceDriverMetal::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	MDRenderPass *pass = (MDRenderPass *)(p_render_pass.id);

	Vector<MTL::Texture *> textures;
	textures.resize(p_attachments.size());
	MTL::RasterizationRateMap *rasterization_rate_map = nullptr;

	for (uint32_t i = 0; i < p_attachments.size(); i += 1) {
		const MDAttachment &a = pass->attachments[i];
		TextureInfo *tex_info = (TextureInfo *)p_attachments[i].id;
		if (tex_info->rasterization_rate_map) {
			rasterization_rate_map = reinterpret_cast<MTL::RasterizationRateMap *>(tex_info->texture.get());
			textures.write[i] = nullptr;
		} else {
			textures.write[i] = tex_info->texture.get();
		}
		if (a.samples > 1) {
			MTL::Texture *tex = textures[i];
			if (tex != nullptr && tex->sampleCount() != a.samples) {
#if DEV_ENABLED
				WARN_PRINT("Mismatched sample count for attachment " + itos(i) + "; expected " + itos(a.samples) + ", got " + itos(tex->sampleCount()));
#endif
			}
		}
	}

	MDFrameBufferTexture *fb = memnew(MDFrameBufferTexture(textures, Size2i(p_width, p_height)));
	fb->rasterization_rate_map = rasterization_rate_map;
	return FramebufferID(fb);
}

void RenderingDeviceDriverMetal::framebuffer_free(FramebufferID p_framebuffer) {
	MDFrameBuffer *obj = (MDFrameBuffer *)(p_framebuffer.id);
	if (obj) {
		memdelete(obj);
	}
}

#pragma mark - Shader

void RenderingDeviceDriverMetal::evict_compute_pso_for_library(const SHA256Digest &p_library_key) {
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MutexLock lock(pipeline_state_cache_mutex);
	if (compute_shader_owners_by_library.has(p_library_key)) {
		return;
	}
	if (LocalVector<ComputePipelineCacheKey> *keys = compute_pso_keys_by_library.getptr(p_library_key)) {
		uint64_t evicted = 0;
		for (const ComputePipelineCacheKey &key : *keys) {
			if (compute_pso_cache.erase(key)) {
				++evicted;
			}
		}
		compute_pso_keys_by_library.erase(p_library_key);
		if (evicted) {
			total_compute_pso_cache_evictions.fetch_add(evicted, std::memory_order_relaxed);
		}
	}
	if (LocalVector<ComputePipelineCacheKey> *failed_keys = failed_compute_pso_keys_by_library.getptr(p_library_key)) {
		for (const ComputePipelineCacheKey &key : *failed_keys) {
			failed_compute_pso_keys.erase(key);
		}
		failed_compute_pso_keys_by_library.erase(p_library_key);
	}
}

void RenderingDeviceDriverMetal::_record_failed_render_pso(const RenderPipelineCacheKey &p_key) {
	MutexLock lock(pipeline_state_cache_mutex);
	if (!failed_render_pso_keys.has(p_key)) {
		if (failed_render_pso_keys.size() >= MAX_FAILED_PSO_CACHE_ENTRIES) {
			failed_render_pso_keys.clear();
		}
		failed_render_pso_keys.insert(p_key);
	}
}

void RenderingDeviceDriverMetal::_record_failed_compute_pso(const ComputePipelineCacheKey &p_key) {
	MutexLock lock(pipeline_state_cache_mutex);
	if (!failed_compute_pso_keys.has(p_key)) {
		if (failed_compute_pso_keys.size() >= MAX_FAILED_PSO_CACHE_ENTRIES) {
			failed_compute_pso_keys.clear();
			failed_compute_pso_keys_by_library.clear();
		}
		failed_compute_pso_keys.insert(p_key);
		failed_compute_pso_keys_by_library[p_key.library_key].push_back(p_key);
	}
}

void RenderingDeviceDriverMetal::_erase_failed_compute_pso_locked(const ComputePipelineCacheKey &p_key) {
	if (!failed_compute_pso_keys.erase(p_key)) {
		return;
	}
	if (LocalVector<ComputePipelineCacheKey> *failed_keys = failed_compute_pso_keys_by_library.getptr(p_key.library_key)) {
		for (uint32_t k = 0; k < failed_keys->size(); ++k) {
			if ((*failed_keys)[k] == p_key) {
				failed_keys->remove_at_unordered(k);
				break;
			}
		}
		if (failed_keys->is_empty()) {
			failed_compute_pso_keys_by_library.erase(p_key.library_key);
		}
	}
}

void RenderingDeviceDriverMetal::shader_cache_free_entry(ShaderCacheEntry *p_entry) {
	SHA256Digest evicted_key;
	bool should_evict_compute_pso = false;
	{
		MutexLock lock(_shader_cache_lock);
		// Only remove the map slot if it still refers to this exact entry. A concurrent
		// creation for the same hash may have replaced it, in which case that newer entry
		// (and its library) must be left untouched.
		if (ShaderCacheEntry **pentry = _shader_cache.getptr(p_entry->key); pentry != nullptr && *pentry == p_entry) {
			evicted_key = p_entry->key;
			should_evict_compute_pso = true;
			_shader_cache.erase(p_entry->key);
		}
		memdelete(p_entry);
	}
	if (should_evict_compute_pso) {
		evict_compute_pso_for_library(evicted_key);
	}
}

std::optional<std::shared_ptr<MDLibrary>> RenderingDeviceDriverMetal::shader_cache_get_library(const SHA256Digest &key) {
	std::shared_ptr<MDLibrary> dropped_prewarm;
	std::optional<std::shared_ptr<MDLibrary>> result;
	{
		MutexLock lock(_shader_cache_lock);

		if (ShaderCacheEntry **p = _shader_cache.getptr(key); p != nullptr) {
			if (std::shared_ptr<MDLibrary> lib = (*p)->library.lock()) {
				if (std::shared_ptr<MDLibrary> *ep = _prewarmed_libraries.getptr(key); ep != nullptr) {
					dropped_prewarm = std::move(*ep);
					_prewarmed_libraries.erase(key);
					for (uint32_t i = 0; i < _prewarmed_order.size();) {
						if (memcmp(_prewarmed_order[i].data, key.data, sizeof(key.data)) == 0) {
							_prewarmed_order.remove_at(i);
						} else {
							++i;
						}
					}
				}
				result = std::move(lib);
			} else {
				// Library was released; remove stale cache entry and recreate.
				_shader_cache.erase(key);
				if (std::shared_ptr<MDLibrary> *ep = _prewarmed_libraries.getptr(key); ep != nullptr) {
					dropped_prewarm = std::move(*ep);
					_prewarmed_libraries.erase(key);
					for (uint32_t i = 0; i < _prewarmed_order.size();) {
						if (memcmp(_prewarmed_order[i].data, key.data, sizeof(key.data)) == 0) {
							_prewarmed_order.remove_at(i);
						} else {
							++i;
						}
					}
				}
			}
		}
	}
	if (dropped_prewarm) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		dropped_prewarm.reset();
	}
	return result;
}

void RenderingDeviceDriverMetal::shader_cache_set_entry(const SHA256Digest &key, ShaderCacheEntry *p_entry) {
	MutexLock lock(_shader_cache_lock);
	_shader_cache[key] = p_entry;
}

void RenderingDeviceDriverMetal::_erase_prewarmed_library(const SHA256Digest &p_key) {
	std::shared_ptr<MDLibrary> dropped;
	{
		MutexLock lock(_shader_cache_lock);
		if (std::shared_ptr<MDLibrary> *ep = _prewarmed_libraries.getptr(p_key); ep != nullptr) {
			dropped = std::move(*ep);
			_prewarmed_libraries.erase(p_key);
			for (uint32_t i = 0; i < _prewarmed_order.size();) {
				if (memcmp(_prewarmed_order[i].data, p_key.data, sizeof(p_key.data)) == 0) {
					_prewarmed_order.remove_at(i);
				} else {
					++i;
				}
			}
		}
	}
	if (dropped) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		dropped.reset();
	}
}

template <typename T, typename U>
struct is_layout_compatible
		: std::bool_constant<
				  sizeof(T) == sizeof(U) &&
				  alignof(T) == alignof(U) &&
				  std::is_trivially_copyable_v<T> &&
				  std::is_trivially_copyable_v<U>> {};
static_assert(is_layout_compatible<UniformInfo::Indexes, RenderingShaderContainerMetal::UniformData::Indexes>::value, "UniformInfo::Indexes layout does not match RenderingShaderContainerMetal::UniformData::Indexes layout");

API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0))
static void update_uniform_info(const RenderingShaderContainerMetal::UniformData &p_data, UniformInfo &r_ui) {
	r_ui.active_stages = p_data.active_stages;
	r_ui.dataType = static_cast<MTL::DataType>(p_data.data_type);
	memcpy(&r_ui.slot, &p_data.slot, sizeof(UniformInfo::Indexes));
	memcpy(&r_ui.arg_buffer, &p_data.arg_buffer, sizeof(UniformInfo::Indexes));
	r_ui.access = static_cast<MTL::BindingAccess>(p_data.access);
	r_ui.usage = static_cast<MTL::ResourceUsage>(p_data.usage);
	r_ui.textureType = static_cast<MTL::TextureType>(p_data.texture_type);
	r_ui.imageFormat = p_data.image_format;
	r_ui.arrayLength = p_data.array_length;
	r_ui.isMultisampled = p_data.is_multisampled;
}

static PackedByteArray metal_library_key(const RenderingShaderContainerMetal::StageData &shader_data,
		const RenderingShaderContainerMetal::HeaderData &mtl_reflection_data, uint32_t stage, uint32_t p_flags,
		bool effective_disable, const MetalDeviceProfile &device_profile, const MetalDeviceProperties *device_properties,
		const Vector<uint8_t> &decompressed_code, ShaderCompilePolicy::LibraryKeyInput &key_input,
		NS::SharedPtr<MTL::CompileOptions> &options) {
	key_input.compile_path_version = shader_data.compile_path_version;
	key_input.stage = stage;
	key_input.requested_flags = static_cast<uint32_t>(p_flags);
	key_input.effective_disable = effective_disable;
	key_input.msl_version = mtl_reflection_data.msl_version;
	key_input.position_invariance = shader_data.is_position_invariant;
	key_input.enable_logging = mtl_reflection_data.needs_debug_logging();
	key_input.compiled_platform = uint32_t(mtl_reflection_data.profile.platform);
	key_input.compiled_gpu_family = uint32_t(mtl_reflection_data.profile.gpu);
	key_input.profile_min_os_version = mtl_reflection_data.profile.min_os_version;
	key_input.binary_os_min_version = shader_data.library_size ? uint32_t(mtl_reflection_data.os_min_version) : UINT32_MAX;
	key_input.actual_platform = uint32_t(device_profile.platform);
	key_input.actual_gpu_family = uint32_t(device_profile.gpu);
	key_input.actual_os_version = device_properties->os_version;
	key_input.origin = shader_data.library_size ? 1 : 0;
	key_input.library_size = shader_data.library_size;
	if (shader_data.library_size) {
		SHA256Digest metallib_digest(reinterpret_cast<const char *>(decompressed_code.ptr() + shader_data.source_size), shader_data.library_size);
		memcpy(key_input.metallib_sha256, metallib_digest.data, sizeof(key_input.metallib_sha256));
	}
	if (!shader_data.library_size) {
		options = make_shader_compile_options(mtl_reflection_data.msl_version, mtl_reflection_data.needs_debug_logging(), shader_data.is_position_invariant, effective_disable);
	}
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000 || __IPHONE_OS_VERSION_MAX_ALLOWED >= 180000 || __TV_OS_VERSION_MAX_ALLOWED >= 180000 || defined(VISIONOS_ENABLED)
	if (__builtin_available(macOS 15.0, iOS 18.0, tvOS 18.0, visionOS 2.0, *)) {
		if (options) {
			key_input.math_floating_point_functions = uint32_t(options->mathFloatingPointFunctions());
		}
	}
#endif
	return ShaderCompilePolicy::library_key_with_source(key_input, decompressed_code.ptr(), shader_data.source_size);
}

bool RenderingDeviceDriverMetal::_unspecialized_compute_key(const Ref<RenderingShaderContainerMetal> &p_container, const SHA256Digest &p_library_key, ComputePipelineCacheKey &r_key) {
	const ShaderReflection refl = p_container->get_shader_reflection();
	const uint32_t uniform_sets_count = p_container->get_metal_shader_reflection().uniform_sets.size();
	const bool uses_arg_bufs = p_container->mtl_reflection_data.uses_argument_buffers();
	if (!refl.specialization_constants.is_empty() || (uses_arg_bufs && uniform_sets_count > 64u) || uniform_sets_count > refl.uniform_sets.size()) {
		return false;
	}
	r_key.library_key = p_library_key;
	r_key.uses_argument_buffers = uses_arg_bufs;
	if (uses_arg_bufs) {
		r_key.argument_buffer_count = uniform_sets_count;
		for (uint32_t si = 0; si < uniform_sets_count; ++si) {
			const Vector<ShaderUniform> &refl_set = refl.uniform_sets.ptr()[si];
			for (uint32_t ui = 0; ui < refl_set.size(); ++ui) {
				const UniformType ut = refl_set.ptr()[ui].type;
				if (ut == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC || ut == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC) {
					r_key.dynamic_buffer_mask |= (uint64_t(1) << si);
					break;
				}
			}
		}
	}
	uint32_t h = hash_murmur3_buffer(r_key.library_key.data, sizeof(r_key.library_key.data));
	h = hash_murmur3_one_32(r_key.uses_argument_buffers ? 1u : 0u, h);
	h = hash_murmur3_one_32(r_key.argument_buffer_count, h);
	h = hash_murmur3_one_64(r_key.dynamic_buffer_mask, h);
	r_key.cached_hash = hash_fmix32(h);
	return true;
}

bool RenderingDeviceDriverMetal::_unspecialized_compute_header_key(const Ref<RenderingShaderContainerMetal> &p_container,
		const RenderingShaderContainer::Shader &p_shader,
		const RenderingShaderContainerMetal::StageData &p_stage_data,
		bool p_effective_disable,
		ComputePipelineHeaderKey &r_key) {
	if (p_shader.code_compressed_bytes.size() > int64_t(INT32_MAX)) {
		return false;
	}
	const ShaderReflection refl = p_container->get_shader_reflection();
	const uint32_t uniform_sets_count = p_container->get_metal_shader_reflection().uniform_sets.size();
	const bool uses_arg_bufs = p_container->mtl_reflection_data.uses_argument_buffers();
	if (!refl.specialization_constants.is_empty() || (uses_arg_bufs && uniform_sets_count > 64u) || uniform_sets_count > refl.uniform_sets.size()) {
		return false;
	}
	const RenderingShaderContainerMetal::HeaderData &hdr = p_container->mtl_reflection_data;
	r_key = ComputePipelineHeaderKey{};
	r_key.source_hash = p_stage_data.hash;
	const int compressed_len = int(p_shader.code_compressed_bytes.size());
	r_key.compressed_size = uint32_t(compressed_len);
	if (compressed_len > 0) {
		r_key.compressed_hash_lo = hash_murmur3_buffer(p_shader.code_compressed_bytes.ptr(), compressed_len, HASH_MURMUR3_SEED);
		r_key.compressed_hash_hi = hash_murmur3_buffer(p_shader.code_compressed_bytes.ptr(), compressed_len, 0x9e3779b9u);
	}
	r_key.decompressed_size = p_shader.code_decompressed_size;
	r_key.compression_flags = p_shader.code_compression_flags;
	r_key.source_size = p_stage_data.source_size;
	r_key.library_size = p_stage_data.library_size;
	r_key.requested_flags = static_cast<uint32_t>(p_container->get_compile_flags());
	r_key.msl_version = hdr.msl_version;
	r_key.compiled_platform = uint32_t(hdr.profile.platform);
	r_key.compiled_gpu_family = uint32_t(hdr.profile.gpu);
	r_key.profile_min_os_version = hdr.profile.min_os_version;
	r_key.binary_os_min_version = p_stage_data.library_size ? uint32_t(hdr.os_min_version) : UINT32_MAX;
	r_key.packed_bits = (p_stage_data.compile_path_version & 0xffu) |
			(p_effective_disable ? (1u << 8) : 0u) |
			(p_stage_data.is_position_invariant ? (1u << 9) : 0u) |
			(hdr.needs_debug_logging() ? (1u << 10) : 0u) |
			(uses_arg_bufs ? (1u << 11) : 0u);
	if (uses_arg_bufs) {
		r_key.argument_buffer_count = uniform_sets_count;
		for (uint32_t si = 0; si < uniform_sets_count; ++si) {
			const Vector<ShaderUniform> &refl_set = refl.uniform_sets.ptr()[si];
			for (uint32_t ui = 0; ui < refl_set.size(); ++ui) {
				const UniformType ut = refl_set.ptr()[ui].type;
				if (ut == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC || ut == UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC) {
					r_key.dynamic_buffer_mask |= (uint64_t(1) << si);
					break;
				}
			}
		}
	}
	uint32_t h = hash_murmur3_buffer(r_key.source_hash.data, sizeof(r_key.source_hash.data));
	h = hash_murmur3_one_32(r_key.compressed_hash_lo, h);
	h = hash_murmur3_one_32(r_key.compressed_hash_hi, h);
	h = hash_murmur3_one_32(r_key.compressed_size, h);
	h = hash_murmur3_one_32(r_key.decompressed_size, h);
	h = hash_murmur3_one_32(r_key.compression_flags, h);
	h = hash_murmur3_one_32(r_key.source_size, h);
	h = hash_murmur3_one_32(r_key.library_size, h);
	h = hash_murmur3_one_32(r_key.requested_flags, h);
	h = hash_murmur3_one_32(r_key.msl_version, h);
	h = hash_murmur3_one_32(r_key.compiled_platform, h);
	h = hash_murmur3_one_32(r_key.compiled_gpu_family, h);
	h = hash_murmur3_one_32(r_key.profile_min_os_version, h);
	h = hash_murmur3_one_32(r_key.binary_os_min_version, h);
	h = hash_murmur3_one_32(r_key.packed_bits, h);
	h = hash_murmur3_one_32(r_key.argument_buffer_count, h);
	h = hash_murmur3_one_64(r_key.dynamic_buffer_mask, h);
	r_key.cached_hash = hash_fmix32(h);
	return true;
}

Error RenderingDeviceDriverMetal::shader_prewarm_container_async(const Ref<RenderingShaderContainer> &p_shader_container, bool p_wait_ready) {
	if (archive_tearing_down.load(std::memory_order_acquire) || p_shader_container.is_null() || device == nullptr || device_properties == nullptr) {
		return ERR_UNAVAILABLE;
	}
	Ref<RenderingShaderContainerMetal> shader_container = p_shader_container;
	if (shader_container.is_null() || shader_container->is_invalid()) {
		return ERR_INVALID_DATA;
	}
	using RSCM = RenderingShaderContainerMetal;
	RSCM::HeaderData &mtl_reflection_data = shader_container->mtl_reflection_data;
	Vector<RenderingShaderContainer::Shader> &shaders = shader_container->shaders;
	Vector<RSCM::StageData> &mtl_shaders = shader_container->mtl_shaders;
	if (!mtl_reflection_data.has_valid_profile() ||
			(!device_properties->features.argument_buffers_supported() && mtl_reflection_data.uses_argument_buffers()) ||
			device_properties->features.highestFamily < static_cast<MTL::GPUFamily>(mtl_reflection_data.profile.gpu) ||
			device_properties->features.msl_max_version < mtl_reflection_data.msl_version ||
			mtl_reflection_data.profile.platform != device_profile.platform ||
			shaders.size() != mtl_shaders.size() || shaders.is_empty()) {
		return ERR_INVALID_DATA;
	}
	compute_archive_active_compiles.fetch_add(1, std::memory_order_acq_rel);
	DEFER([this]() { compute_archive_active_compiles.fetch_sub(1, std::memory_order_release); });
	NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	Vector<uint8_t> decompressed_code;
	for (uint32_t shader_index = 0; shader_index < shaders.size(); shader_index++) {
		const RenderingShaderContainer::Shader &shader = shaders[shader_index];
		const RSCM::StageData &shader_data = mtl_shaders[shader_index];
		if (shader.shader_stage != RDD::ShaderStage::SHADER_STAGE_COMPUTE || shader_data.source_size == 0 || (shader_data.library_size && !p_wait_ready)) {
			return ERR_INVALID_DATA;
		}
		if (shader_data.compile_path_version != 1 || shader_data.supports_fast_math > 1 || shader_data.is_position_invariant > 1) {
			return ERR_INVALID_DATA;
		}
		const bool effective_disable = ShaderCompilePolicy::effective_disable(shader_container->get_compile_flags(), shader_data.supports_fast_math);
		const uint64_t payload_size = uint64_t(shader_data.source_size) + shader_data.library_size;
		if (shader_data.effective_disable_fast_math != uint32_t(effective_disable) ||
				payload_size != (shader.code_decompressed_size ? shader.code_decompressed_size : uint64_t(shader.code_compressed_bytes.size())) ||
				(shader.code_compression_flags & ~uint32_t(RenderingShaderContainer::COMPRESSION_FLAG_ZSTD)) ||
				(shader.code_compression_flags && !shader.code_decompressed_size) ||
				(shader_data.library_size && (mtl_reflection_data.os_min_version.is_null() || mtl_reflection_data.os_min_version > device_properties->os_version))) {
			return ERR_INVALID_DATA;
		}
		ComputePipelineHeaderKey header_key;
		bool header_key_valid = false;
		if (p_wait_ready && (shader_data.library_size || _shader_load_strategy == ShaderLoadStrategy::LAZY)) {
			header_key_valid = _unspecialized_compute_header_key(shader_container, shader, shader_data, effective_disable, header_key);
			if (header_key_valid) {
				bool fast_cached = false;
				{
					MutexLock lock(pipeline_state_cache_mutex);
					if (const ComputePipelineCacheKey *mapped_key = compute_pso_header_index.getptr(header_key)) {
						if (ComputePipelineCacheEntry *existing_pso = compute_pso_cache.getptr(*mapped_key)) {
							existing_pso->last_used_tick = ++compute_pso_cache_lru_clock;
							fast_cached = true;
						} else {
							compute_pso_header_index.erase(header_key);
						}
					}
				}
				if (fast_cached) {
					continue;
				}
			}
		}
		if (shader.code_decompressed_size > 0) {
			decompressed_code.resize(shader.code_decompressed_size);
			if (!shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size())) {
				return ERR_INVALID_DATA;
			}
		} else {
			decompressed_code = shader.code_compressed_bytes;
		}
		SHA256Digest source_digest(reinterpret_cast<const char *>(decompressed_code.ptr()), shader_data.source_size);
		if (memcmp(source_digest.data, shader_data.hash.data, sizeof(source_digest.data)) != 0) {
			return ERR_INVALID_DATA;
		}
		ShaderCompilePolicy::LibraryKeyInput key_input;
		NS::SharedPtr<MTL::CompileOptions> options;
		const PackedByteArray key_bytes = metal_library_key(shader_data, mtl_reflection_data, shader.shader_stage,
				static_cast<uint32_t>(shader_container->get_compile_flags()), effective_disable, device_profile, device_properties, decompressed_code, key_input, options);
		if (key_bytes.size() != 32) {
			return ERR_INVALID_DATA;
		}
		const SHA256Digest library_key(reinterpret_cast<const char *>(key_bytes.ptr()));
		if (p_wait_ready && (shader_data.library_size || _shader_load_strategy == ShaderLoadStrategy::LAZY)) {
			ComputePipelineCacheKey cache_key;
			if (_unspecialized_compute_key(shader_container, library_key, cache_key)) {
				const bool uses_arg_bufs = cache_key.uses_argument_buffers;
				const uint32_t uniform_sets_count = cache_key.argument_buffer_count;
				bool already_cached = false;
				{
					MutexLock lock(pipeline_state_cache_mutex);
					if (ComputePipelineCacheEntry *existing_pso = compute_pso_cache.getptr(cache_key)) {
						existing_pso->last_used_tick = ++compute_pso_cache_lru_clock;
						if (header_key_valid) {
							if (compute_pso_header_index.size() >= _max_compute_pso_cache_entries() * 2u) {
								compute_pso_header_index.clear();
							}
							compute_pso_header_index.insert(header_key, cache_key);
						}
						already_cached = true;
					}
				}
				if (already_cached) {
					continue;
				}

				NS::SharedPtr<NS::AutoreleasePool> pso_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
				NS::Error *lib_err = nullptr;
				NS::SharedPtr<MTL::Library> temp_lib;
				if (shader_data.library_size) {
					dispatch_data_t binary = dispatch_data_create(decompressed_code.ptr() + shader_data.source_size, shader_data.library_size, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
					temp_lib = NS::TransferPtr(device->newLibrary(binary, &lib_err));
					dispatch_release(binary);
					if (!temp_lib || lib_err) {
						ERR_FAIL_V_MSG(ERR_CANT_CREATE, "Unable to load the Metal compute library during prewarm.");
					}
				} else {
					NS::SharedPtr<NS::String> source_ns = NS::TransferPtr(
							NS::String::alloc()->init((void *)decompressed_code.ptr(), shader_data.source_size, NS::UTF8StringEncoding));
					temp_lib = NS::TransferPtr(device->newLibrary(source_ns.get(), options.get(), &lib_err));
				}
				if (temp_lib && lib_err == nullptr) {
					NS::SharedPtr<MTL::Function> func = NS::TransferPtr(temp_lib->newFunction(MTLSTR("main0")));
					if (func) {
						NS::SharedPtr<MTL::ComputePipelineDescriptor> desc =
								NS::TransferPtr(MTL::ComputePipelineDescriptor::alloc()->init());
						desc->setComputeFunction(func.get());
						desc->setLabel(conv::to_nsstring(shader_container->shader_name));
						if (uses_arg_bufs) {
							for (uint32_t si = 0; si < uniform_sets_count; ++si) {
								const bool has_dyn = (cache_key.dynamic_buffer_mask & (uint64_t(1) << si)) != 0u;
								desc->buffers()->object(si)->setMutability(
										has_dyn ? MTL::MutabilityMutable : MTL::MutabilityImmutable);
							}
						}
						NS::SharedPtr<MTL::BinaryArchive> local_compute_archive = _ensure_compute_archive(true);
						MTL::BinaryArchive *compute_arc = local_compute_archive.get();
						NS::SharedPtr<MTL::BinaryArchive> local_compute_layers[MAX_READONLY_ARCHIVE_LAYERS];
						uint32_t local_compute_layer_count = 0;
						bool already_in_compute_archive = false;
						bool compute_arc_loaded_from_disk = false;
						bool compute_arc_probed_hit = false;
						if (compute_arc) {
							MutexLock lock(compute_archive_mutex);
							if (compute_archive.get() == compute_arc) {
								already_in_compute_archive = compute_archive_known_keys.has(cache_key);
								compute_arc_loaded_from_disk = compute_archive_loaded_from_disk;
								local_compute_layer_count = compute_archive_readonly_count;
								for (uint32_t li = 0; li < local_compute_layer_count; ++li) {
									local_compute_layers[li] = compute_archive_readonly_layers[li];
								}
							}
						}
						NS::Error *pso_err = nullptr;
						NS::SharedPtr<MTL::ComputePipelineState> state;
						if (compute_arc) {
							NS::Object *arc_objs[MAX_READONLY_ARCHIVE_LAYERS + 1];
							NS::UInteger arc_count = 0;
							for (uint32_t li = 0; li < local_compute_layer_count; ++li) {
								if (local_compute_layers[li]) {
									arc_objs[arc_count++] = local_compute_layers[li].get();
								}
							}
							arc_objs[arc_count++] = compute_arc;
							NS::SharedPtr<NS::Array> archives = NS::TransferPtr(NS::Array::array(arc_objs, arc_count)->retain());
							desc->setBinaryArchives(archives.get());
							{
								std::shared_lock<std::shared_mutex> compute_read_lock(compute_archive_serialize_mutex);
								if (archive_fail_on_miss || compute_arc_loaded_from_disk) {
									NS::Error *probe_err = nullptr;
									state = NS::TransferPtr(device->newComputePipelineState(
											desc.get(), MTL::PipelineOptionFailOnBinaryArchiveMiss, nullptr, &probe_err));
									if (probe_err == nullptr && state) {
										compute_arc_probed_hit = true;
									} else {
										state.reset();
									}
								} else if (already_in_compute_archive) {
									state = NS::TransferPtr(device->newComputePipelineState(
											desc.get(), MTL::PipelineOptionNone, nullptr, &pso_err));
								}
							}
							if (!archive_fail_on_miss && !state && pso_err == nullptr) {
								// Cold compile fallback runs unlocked so worker threads never form
								// a reader-writer lock convoy against addComputePipelineFunctions.
								desc->setBinaryArchives(nullptr);
								state = NS::TransferPtr(device->newComputePipelineState(
										desc.get(), MTL::PipelineOptionNone, nullptr, &pso_err));
								desc->setBinaryArchives(archives.get());
							}
							if (pso_err == nullptr && state) {
								if (already_in_compute_archive || compute_arc_probed_hit) {
									total_compute_archive_hits.fetch_add(1, std::memory_order_relaxed);
									if (compute_arc_probed_hit) {
										MutexLock lock(compute_archive_mutex);
										if (compute_archive.get() == compute_arc) {
											compute_archive_known_keys.insert(cache_key);
										}
									}
								} else {
									total_compute_archive_misses.fetch_add(1, std::memory_order_relaxed);
									std::unique_lock<std::shared_mutex> write_lock(compute_archive_serialize_mutex);
									bool can_add_compute = false;
									{
										MutexLock lock(compute_archive_mutex);
										can_add_compute = (compute_archive.get() == compute_arc) &&
												!compute_archive_known_keys.has(cache_key) &&
												compute_archive_added_pipelines < COMPUTE_ARCHIVE_MAX_PIPELINES;
									}
									if (can_add_compute) {
										NS::Error *arc_err = nullptr;
										if (compute_arc->addComputePipelineFunctions(desc.get(), &arc_err)) {
											MutexLock lock(compute_archive_mutex);
											if (compute_archive.get() == compute_arc) {
												compute_archive_known_keys.insert(cache_key);
												++compute_archive_added_pipelines;
												compute_archive_dirty = true;
												compute_archive_idle_frames = 0;
												compute_archive_activity_this_frame = true;
												total_compute_archive_additions.fetch_add(1, std::memory_order_relaxed);
											}
										}
									}
								}
							}
						} else if (!archive_fail_on_miss) {
							state = NS::TransferPtr(device->newComputePipelineState(
									desc.get(), MTL::PipelineOptionNone, nullptr, &pso_err));
						}
						if (archive_fail_on_miss && !state) {
							ERR_FAIL_V_MSG(ERR_DOES_NOT_EXIST, "Metal compute prewarm failed to find a binary archive pipeline.");
						}
						if (pso_err == nullptr && state) {
							MutexLock lock(pipeline_state_cache_mutex);
							const bool inserted_new = !compute_pso_cache.has(cache_key);
							if (inserted_new && compute_pso_cache.size() >= _max_compute_pso_cache_entries()) {
								const ComputePipelineCacheKey *lru_key = nullptr;
								uint64_t lru_tick = UINT64_MAX;
								for (const KeyValue<ComputePipelineCacheKey, ComputePipelineCacheEntry> &kv : compute_pso_cache) {
									if (lru_key == nullptr || kv.value.last_used_tick < lru_tick) {
										lru_key = &kv.key;
										lru_tick = kv.value.last_used_tick;
									}
								}
								if (lru_key != nullptr) {
									ComputePipelineCacheKey evict_key = *lru_key;
									if (compute_pso_cache.erase(evict_key)) {
										total_compute_pso_cache_evictions.fetch_add(1, std::memory_order_relaxed);
									}
									if (LocalVector<ComputePipelineCacheKey> *lib_keys = compute_pso_keys_by_library.getptr(evict_key.library_key)) {
										for (uint32_t k = 0; k < lib_keys->size(); ++k) {
											if ((*lib_keys)[k] == evict_key) {
												lib_keys->remove_at_unordered(k);
												break;
											}
										}
										if (lib_keys->is_empty()) {
											compute_pso_keys_by_library.erase(evict_key.library_key);
										}
									}
								}
							}
							ComputePipelineCacheEntry entry;
							entry.state = state;
							entry.last_used_tick = ++compute_pso_cache_lru_clock;
							ComputePipelineCacheKey key_copy;
							if (inserted_new || header_key_valid) {
								key_copy = cache_key;
							}
							_erase_failed_compute_pso_locked(cache_key);
							compute_pso_cache.insert(std::move(cache_key), std::move(entry));
							if (header_key_valid) {
								if (compute_pso_header_index.size() >= _max_compute_pso_cache_entries() * 2u) {
									compute_pso_header_index.clear();
								}
								compute_pso_header_index.insert(header_key, key_copy);
							}
							if (inserted_new) {
								compute_pso_keys_by_library[key_copy.library_key].push_back(std::move(key_copy));
							}
							continue;
						}
					}
				}
			}
		}
		// A binary stage must never enter the compressed MSL compilation path.
		if (shader_data.library_size) {
			return ERR_UNAVAILABLE;
		}
		std::shared_ptr<MDLibrary> to_start;
		LocalVector<std::shared_ptr<MDLibrary>> evicted;
		{
			MutexLock lock(_shader_cache_lock);
			if (archive_tearing_down.load(std::memory_order_acquire)) {
				return ERR_UNAVAILABLE;
			}
			if (ShaderCacheEntry **p = _shader_cache.getptr(library_key); p != nullptr) {
				if (std::shared_ptr<MDLibrary> existing = (*p)->library.lock()) {
					to_start = std::move(existing);
				} else {
					_shader_cache.erase(library_key);
					if (_prewarmed_libraries.erase(library_key)) {
						for (uint32_t i = 0; i < _prewarmed_order.size();) {
							if (memcmp(_prewarmed_order[i].data, library_key.data, sizeof(library_key.data)) == 0) {
								_prewarmed_order.remove_at(i);
							} else {
								++i;
							}
						}
					}
				}
			}
			if (!to_start) {
				ShaderCacheEntry *cd = memnew(ShaderCacheEntry(*this, library_key));
				cd->name = shader_container->shader_name;
				cd->stage = shader.shader_stage;
				const uint32_t decomp_size = shader.code_decompressed_size ? shader.code_decompressed_size : uint32_t(shader.code_compressed_bytes.size());
				std::shared_ptr<MDLibrary> library = MDLibrary::create_lazy_compressed(
						cd, device, shader.code_compressed_bytes, decomp_size, shader_data.source_size, shader.code_compression_flags, options.get());
				_shader_cache[library_key] = cd;
				_prewarmed_libraries[library_key] = library;
				_prewarmed_order.push_back(library_key);
				const uint32_t max_prewarmed = _max_prewarmed_compute_libraries();
				while (_prewarmed_libraries.size() > max_prewarmed && !_prewarmed_order.is_empty()) {
					SHA256Digest oldest = _prewarmed_order[0];
					_prewarmed_order.remove_at(0);
					if (std::shared_ptr<MDLibrary> *ep = _prewarmed_libraries.getptr(oldest); ep != nullptr) {
						evicted.push_back(std::move(*ep));
						_prewarmed_libraries.erase(oldest);
					}
				}
				to_start = std::move(library);
			}
		}
		// Drop evicted libraries outside _shader_cache_lock (~MDLibrary calls shader_cache_free_entry).
		for (std::shared_ptr<MDLibrary> &ev : evicted) {
			if (ev) {
				(void)ev->release_loaded_library();
			}
		}
		evicted.clear();
		if (to_start) {
			to_start->mark_used_frame(last_segment_frame.load(std::memory_order_relaxed));
			if (p_wait_ready) {
				// Running on a background worker thread: compile/wait here so
				// Main/Render Thread compute_pipeline_create hits an already-loaded MTLLibrary.
				if (!to_start->acquire_library()) {
					return ERR_CANT_CREATE;
				}
			} else {
				to_start->start_async_compile(_async_prewarm_group);
			}
		}
	}
	return OK;
}

bool RenderingDeviceDriverMetal::shader_prewarm_libraries_async(ShaderID p_shader) {
	if (archive_tearing_down.load(std::memory_order_acquire) || !p_shader) {
		return true;
	}
	MDShader *shader = reinterpret_cast<MDShader *>(p_shader.id);
	const bool is_compute = shader->is_compute();
	if (!is_compute) {
		MDRenderShader *render_shader = static_cast<MDRenderShader *>(shader);
		if (render_shader->has_cached_pso.load(std::memory_order_acquire)) {
			return true;
		}
	}
	std::shared_ptr<MDLibrary> lib_a;
	std::shared_ptr<MDLibrary> lib_b;
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (is_compute) {
			MDComputeShader *compute_shader = static_cast<MDComputeShader *>(shader);
			if (compute_shader->cached_unspecialized_pso) {
				return true;
			}
		}
		shader->collect_libraries(lib_a, lib_b);
	}
	const bool is_render = !is_compute;
	// Match shader_create_from_container (~line 2596): uses_framebuffer_fetch fragment shaders
	// retain unremapped base MSL where [[color(0)]] output/input types can collide
	// (e.g. Flora*SubpassResolve) and are only valid after _get_or_create_remapped_frag_library()
	// runs in render_pipeline_create(). Skip async base-MSL prewarm for lib_b while keeping
	// lib_a (vertex) prewarm active and leaving all_loaded accurate.
	const bool skip_frag_prewarm = is_render && shader->uses_framebuffer_fetch;
	bool all_loaded = true;
	if (lib_a && !lib_a->is_library_loaded()) {
		lib_a->start_async_compile(_async_prewarm_group);
		_track_warm_lazy_library(lib_a, is_render);
		all_loaded = false;
	}
	if (!skip_frag_prewarm && lib_b && !lib_b->is_library_loaded()) {
		lib_b->start_async_compile(_async_prewarm_group);
		_track_warm_lazy_library(lib_b, is_render);
		all_loaded = false;
	}
	return all_loaded;
}

RDD::ShaderID RenderingDeviceDriverMetal::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	Ref<RenderingShaderContainerMetal> shader_container = p_shader_container;
	using RSCM = RenderingShaderContainerMetal;

	if (shader_container->is_invalid()) {
		WARN_PRINT("Metal shader container is invalid and will be recompiled.");
		return RDD::ShaderID();
	}

	CharString shader_name = shader_container->shader_name;
	RSCM::HeaderData &mtl_reflection_data = shader_container->mtl_reflection_data;
	Vector<RenderingShaderContainer::Shader> &shaders = shader_container->shaders;
	Vector<RSCM::StageData> &mtl_shaders = shader_container->mtl_shaders;

	ERR_FAIL_COND_V(!mtl_reflection_data.has_valid_profile(), RDD::ShaderID());

	// We need to regenerate the shader if the cache is moved to an incompatible device or argument buffer support differs.
	ERR_FAIL_COND_V_MSG(!device_properties->features.argument_buffers_supported() && mtl_reflection_data.uses_argument_buffers(),
			RDD::ShaderID(),
			"Shader was compiled with argument buffers enabled, but this device does not support them");

	ERR_FAIL_COND_V_MSG(device_properties->features.msl_max_version < mtl_reflection_data.msl_version,
			RDD::ShaderID(),
			"Shader was compiled for a newer version of Metal");

	MTL::GPUFamily compiled_gpu_family = static_cast<MTL::GPUFamily>(mtl_reflection_data.profile.gpu);
	ERR_FAIL_COND_V_MSG(device_properties->features.highestFamily < compiled_gpu_family,
			RDD::ShaderID(),
			"Shader was generated for a newer Apple GPU");

	ERR_FAIL_COND_V(mtl_reflection_data.profile.platform != device_profile.platform, RDD::ShaderID());
	ERR_FAIL_COND_V(uint32_t(mtl_reflection_data.profile.platform) > uint32_t(MetalDeviceProfile::Platform::visionOS), RDD::ShaderID());
	ERR_FAIL_COND_V(uint32_t(mtl_reflection_data.profile.gpu) < 1001 || uint32_t(mtl_reflection_data.profile.gpu) > 1009, RDD::ShaderID());
	ERR_FAIL_COND_V(shaders.size() != mtl_shaders.size() || shaders.is_empty(), RDD::ShaderID());

	HashMap<RDD::ShaderStage, std::shared_ptr<MDLibrary>> libraries;

	NS::SharedPtr<MTL::ComputePipelineState> prewarmed_state;
	SHA256Digest prewarmed_key;
	PipelineType pipeline_type = PIPELINE_TYPE_RASTERIZATION;
	Vector<uint8_t> decompressed_code;
	bool frag_is_position_invariant = false;
	bool frag_disable_fast_math = false;
	PackedByteArray frag_compressed_code;
	uint32_t frag_code_compression_flags = 0;
	uint32_t frag_code_decompressed_size = 0;
	uint32_t frag_source_size = 0;
	for (uint32_t shader_index = 0; shader_index < shaders.size(); shader_index++) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		const RenderingShaderContainer::Shader &shader = shaders[shader_index];
		const RSCM::StageData &shader_data = mtl_shaders[shader_index];
		if (shader.shader_stage == RDD::ShaderStage::SHADER_STAGE_FRAGMENT) {
			frag_is_position_invariant = shader_data.is_position_invariant;
			frag_compressed_code = shader.code_compressed_bytes;
			frag_code_compression_flags = shader.code_compression_flags;
			frag_code_decompressed_size = shader.code_decompressed_size;
			frag_source_size = shader_data.source_size;
		}

		if (shader.shader_stage == RDD::ShaderStage::SHADER_STAGE_COMPUTE) {
			pipeline_type = PIPELINE_TYPE_COMPUTE;
		}
		ERR_FAIL_COND_V(shader_data.source_size == 0 || shader_data.compile_path_version != 1 || shader_data.supports_fast_math > 1 || shader_data.is_position_invariant > 1, RDD::ShaderID());
		const bool effective_disable = ShaderCompilePolicy::effective_disable(shader_container->get_compile_flags(), shader_data.supports_fast_math);
		if (shader.shader_stage == RDD::ShaderStage::SHADER_STAGE_FRAGMENT) {
			frag_disable_fast_math = effective_disable;
		}
		ERR_FAIL_COND_V(shader_data.effective_disable_fast_math != uint32_t(effective_disable), RDD::ShaderID());
		const uint64_t payload_size = uint64_t(shader_data.source_size) + shader_data.library_size;
		ERR_FAIL_COND_V(payload_size != (shader.code_decompressed_size ? shader.code_decompressed_size : uint64_t(shader.code_compressed_bytes.size())), RDD::ShaderID());
		ERR_FAIL_COND_V(shader.code_compression_flags & ~uint32_t(RenderingShaderContainer::COMPRESSION_FLAG_ZSTD), RDD::ShaderID());
		ERR_FAIL_COND_V(shader.code_compression_flags && !shader.code_decompressed_size, RDD::ShaderID());
		ERR_FAIL_COND_V(shader_data.library_size > 0 && (mtl_reflection_data.os_min_version.is_null() || mtl_reflection_data.os_min_version > device_properties->os_version), RDD::ShaderID());

#ifndef TESTS_ENABLED
		if (shader_data.library_size && shader.shader_stage == RDD::ShaderStage::SHADER_STAGE_COMPUTE) {
			ComputePipelineHeaderKey header_key;
			if (_unspecialized_compute_header_key(shader_container, shader, shader_data, effective_disable, header_key)) {
				bool fast_hit = false;
				{
					MutexLock lock(pipeline_state_cache_mutex);
					if (const ComputePipelineCacheKey *mapped_key = compute_pso_header_index.getptr(header_key)) {
						if (ComputePipelineCacheEntry *entry = compute_pso_cache.getptr(*mapped_key)) {
							entry->last_used_tick = ++compute_pso_cache_lru_clock;
							prewarmed_state = entry->state;
							prewarmed_key = mapped_key->library_key;
							fast_hit = true;
						} else {
							compute_pso_header_index.erase(header_key);
						}
					}
				}
				if (fast_hit) {
					continue;
				}
			}
		}
#endif

		if (shader.code_decompressed_size > 0) {
			decompressed_code.resize(shader.code_decompressed_size);
			bool decompressed = shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size());
			ERR_FAIL_COND_V_MSG(!decompressed, RDD::ShaderID(), vformat("Failed to decompress code on shader stage %s.", String(RDD::SHADER_STAGE_NAMES[shader.shader_stage])));
		} else {
			decompressed_code = shader.code_compressed_bytes;
		}

		SHA256Digest source_digest(reinterpret_cast<const char *>(decompressed_code.ptr()), shader_data.source_size);
		ERR_FAIL_COND_V(memcmp(source_digest.data, shader_data.hash.data, sizeof(source_digest.data)) != 0, RDD::ShaderID());
		ShaderCompilePolicy::LibraryKeyInput key_input;
		NS::SharedPtr<MTL::CompileOptions> options;
		const PackedByteArray key_bytes = metal_library_key(shader_data, mtl_reflection_data, shader.shader_stage,
				static_cast<uint32_t>(shader_container->get_compile_flags()), effective_disable, device_profile, device_properties, decompressed_code, key_input, options);
		ERR_FAIL_COND_V(key_bytes.size() != 32, RDD::ShaderID());
		const SHA256Digest library_key(reinterpret_cast<const char *>(key_bytes.ptr()));
#ifdef TESTS_ENABLED
		Dictionary audit;
		audit["shader_name"] = String::utf8(shader_name.get_data());
		audit["stage"] = int(shader.shader_stage);
		audit["source_digest"] = String::hex_encode_buffer(source_digest.data, sizeof(source_digest.data));
		audit["library_key"] = String::hex_encode_buffer(key_bytes.ptr(), key_bytes.size());
		audit["required_flags"] = key_input.requested_flags;
		audit["effective_disable"] = effective_disable;
		audit["compile_path"] = shader_data.library_size ? "precompiled_metallib" : "runtime_source";
		audit["phase"] = "library_lookup";
		audit["cache_hit"] = false;
		if (shader_data.library_size) {
			audit["metallib_digest"] = String::hex_encode_buffer(key_input.metallib_sha256, 32);
			audit["library_size"] = shader_data.library_size;
			audit["container_digest"] = shader_container->get_loaded_container_digest();
			audit["container_size"] = shader_container->get_loaded_container_size();
		}
#endif
		if (shader_data.library_size && shader.shader_stage == RDD::ShaderStage::SHADER_STAGE_COMPUTE) {
			ComputePipelineCacheKey key;
			if (_unspecialized_compute_key(shader_container, library_key, key)) {
				MutexLock lock(pipeline_state_cache_mutex);
				if (ComputePipelineCacheEntry *entry = compute_pso_cache.getptr(key)) {
					entry->last_used_tick = ++compute_pso_cache_lru_clock;
					prewarmed_state = entry->state;
					prewarmed_key = library_key;
					continue;
				}
			}
		}
		if (std::optional<std::shared_ptr<MDLibrary>> lib = shader_cache_get_library(library_key); lib) {
#ifdef TESTS_ENABLED
			audit["cache_hit"] = true;
			const uint64_t creation_seq = (*lib)->audit_creation_seq();
			audit["creation_seq"] = creation_seq ? Variant(creation_seq) : Variant();
			ShaderCompileAudit::emit(audit);
#endif
			libraries[shader.shader_stage] = std::move(*lib);
			continue;
		}
#ifdef TESTS_ENABLED
		ShaderCompileAudit::emit(audit);
		if (options) {
			audit["phase"] = "runtime_options";
			audit["actual_options"] = observe_shader_compile_options(options.get());
			ShaderCompileAudit::emit(audit);
		}
#endif
		ShaderCacheEntry *cd = memnew(ShaderCacheEntry(*this, library_key));
#ifdef TESTS_ENABLED
		cd->audit_context = audit;
#endif
		cd->name = shader_name;
		cd->stage = shader.shader_stage;

		std::shared_ptr<MDLibrary> library;
		if (shader_data.library_size > 0) {
			if (mtl_reflection_data.os_min_version > device_properties->os_version) {
				memdelete(cd);
				ERR_FAIL_V_MSG(RDD::ShaderID(), "Metal shader binary was generated for a newer target OS");
			}
#ifdef TESTS_ENABLED
			audit["phase"] = "binary_load";
			cd->creation_seq = ShaderCompileAudit::emit(audit);
#endif
			dispatch_data_t binary = dispatch_data_create(decompressed_code.ptr() + shader_data.source_size, shader_data.library_size, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
			library = MDLibrary::create(cd, device, binary);
			dispatch_release(binary);
		} else {
			const ShaderLoadStrategy stage_strategy = (_shader_load_strategy == ShaderLoadStrategy::LAZY ||
															  (shader.shader_stage == RDD::SHADER_STAGE_FRAGMENT && mtl_reflection_data.uses_framebuffer_fetch()))
					? ShaderLoadStrategy::LAZY
					: _shader_load_strategy;
			if (stage_strategy == ShaderLoadStrategy::LAZY) {
				// Retain compact zstd-compressed MSL bytes instead of an eagerly decompressed NS::String
				// (BUG-188B). Decompressed transiently inside MDLazyLibrary::_load_locked().
				const uint32_t decomp_size = shader.code_decompressed_size ? shader.code_decompressed_size : uint32_t(shader.code_compressed_bytes.size());
				library = MDLibrary::create_lazy_compressed(cd, device, shader.code_compressed_bytes, decomp_size, shader_data.source_size, shader.code_compression_flags, options.get());
#if TARGET_OS_OSX
				// BUG-M1: Do not attach offline xcrun -O3 .metallib AirCacheSpec by default when
				// MTLBinaryArchive persistence is active. Switching a render shader from runtime
				// MSL (Run 1) to xcrun -O3 .metallib (Run 2) changes its MTL::Function hash and
				// causes 100% MTLBinaryArchive misses across runs. Pre-baked AOT .metallib units
				// from .pck use the shader_data.library_size > 0 branch above and are unaffected.
				if (library &&
						render_air_cache_enabled &&
						pipeline_cache_mode == PipelineCacheMode::PERSIST &&
						!mtl_reflection_data.needs_debug_logging() &&
						(shader.shader_stage == RDD::SHADER_STAGE_VERTEX ||
								shader.shader_stage == RDD::SHADER_STAGE_FRAGMENT) &&
						shader_data.source_size >= RENDER_AIR_CACHE_MIN_SOURCE_BYTES) {
					MDLibrary::AirCacheSpec air_spec;
					air_spec.path = _pipeline_get_air_cache_dir().path_join(String::hex_encode_buffer(key_bytes.ptr(), key_bytes.size()) + ".metallib");
					air_spec.msl_version = mtl_reflection_data.msl_version;
					air_spec.position_invariant = shader_data.is_position_invariant != 0;
					air_spec.disable_fast_math = effective_disable;
					library->set_air_cache_spec(air_spec);
				}
#endif
			} else {
				NS::SharedPtr<NS::String> source = NS::TransferPtr(NS::String::alloc()->init((void *)decompressed_code.ptr(), shader_data.source_size, NS::UTF8StringEncoding));
				library = MDLibrary::create(cd, device, source.get(), options.get(), stage_strategy);
			}
		}

		shader_cache_set_entry(library_key, cd);
		libraries[shader.shader_stage] = library;
	}

	ShaderReflection refl = shader_container->get_shader_reflection();
	RSCM::MetalShaderReflection mtl_refl = shader_container->get_metal_shader_reflection();

	Vector<UniformSet> uniform_sets;
	uint32_t uniform_sets_count = mtl_refl.uniform_sets.size();
	uniform_sets.resize(uniform_sets_count);

	DynamicOffsetLayout dynamic_offset_layout;
	uint8_t dynamic_offset = 0;

	// Create sets.
	for (uint32_t i = 0; i < uniform_sets_count; i++) {
		UniformSet &set = uniform_sets.write[i];
		const Vector<ShaderUniform> &refl_set = refl.uniform_sets.ptr()[i];
		const Vector<RSCM::UniformData> &mtl_set = mtl_refl.uniform_sets.ptr()[i];
		uint32_t set_size = mtl_set.size();
		set.uniforms.resize(set_size);

		uint8_t dynamic_count = 0;
		bool has_storage_buffer = false;

		LocalVector<UniformInfo>::Iterator iter = set.uniforms.begin();
		for (uint32_t j = 0; j < set_size; j++) {
			const ShaderUniform &uniform = refl_set.ptr()[j];
			has_storage_buffer |= uniform.type == UNIFORM_TYPE_STORAGE_BUFFER || uniform.type == UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
			const RSCM::UniformData &bind = mtl_set.ptr()[j];

			switch (uniform.type) {
				case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC:
				case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
					set.dynamic_uniforms.push_back(j);
					dynamic_count++;
				} break;
				default: {
				} break;
			}

			UniformInfo &ui = *iter;
			++iter;
			update_uniform_info(bind, ui);
			ui.binding = uniform.binding;
			set.active_stages.set_flag(ui.active_stages);

			if (ui.arg_buffer.texture == UINT32_MAX && ui.arg_buffer.buffer == UINT32_MAX && ui.arg_buffer.sampler == UINT32_MAX) {
				// No bindings.
				continue;
			}
#define VAL(x) (x == UINT32_MAX ? 0 : x)
			const uint64_t end = uint64_t(std::max({ VAL(ui.arg_buffer.texture), VAL(ui.arg_buffer.buffer), VAL(ui.arg_buffer.sampler) })) + std::max(ui.arrayLength, 1u);
			ERR_FAIL_COND_V_MSG(end > uint64_t(INT32_MAX) / sizeof(uint64_t), ShaderID(), "Metal argument layout exceeds the allocation limit.");
			set.buffer_size = std::max(set.buffer_size, uint32_t(end * sizeof(uint64_t)));
#undef VAL
		}
		// Layout depends only on the reflected set, never active-stage usage or
		// OpArrayLength presence. A no-length shader can create a set for another
		// compatible shader that does use length(). The tail shares ownership of
		// the ordinary argument allocation (or its per-command dynamic copy).
		if (has_storage_buffer) {
			ERR_FAIL_COND_V_MSG(!set.buffer_sizes.initialize(set.buffer_size / sizeof(uint64_t)), ShaderID(), "Metal buffer-size table exceeds the argument allocation limit.");
			set.buffer_size = set.buffer_sizes.allocation_size;
		}

		if (dynamic_count > 0) {
			dynamic_offset_layout.set_offset_count(i, dynamic_offset, dynamic_count);
			dynamic_offset += dynamic_count;
		}
	}

	MDShader *shader = nullptr;
	if (pipeline_type == PIPELINE_TYPE_COMPUTE) {
		MDComputeShader *cs = new MDComputeShader(
				shader_name,
				uniform_sets,
				mtl_reflection_data.uses_argument_buffers(),
				prewarmed_state ? nullptr : libraries[RDD::ShaderStage::SHADER_STAGE_COMPUTE]);

		cs->local = MTL::Size(refl.compute_local_size[0], refl.compute_local_size[1], refl.compute_local_size[2]);
		cs->has_specialization_constants = !refl.specialization_constants.is_empty();
		bool writes_tex = false;
		for (uint32_t s = 0; s < uint32_t(cs->sets.size()) && !writes_tex; ++s) {
			const LocalVector<UniformInfo> &set_uniforms = cs->sets[s].uniforms;
			for (uint32_t u = 0; u < set_uniforms.size(); ++u) {
				const UniformInfo &ui = set_uniforms[u];
				if ((ui.usage & MTL::ResourceUsageWrite) != 0 &&
						(ui.dataType == MTL::DataTypeTexture ||
								ui.slot.texture != UINT32_MAX ||
								ui.arg_buffer.texture != UINT32_MAX)) {
					writes_tex = true;
					break;
				}
			}
		}
		cs->writes_texture = writes_tex;
		if (prewarmed_state || (cs->kernel && cs->kernel->get_cache_key() != nullptr)) {
			cs->library_key = prewarmed_state ? prewarmed_key : *cs->kernel->get_cache_key();
			cs->cached_unspecialized_pso = std::move(prewarmed_state);
			cs->has_library_key = true;
			MutexLock lock(pipeline_state_cache_mutex);
			uint32_t &owners = compute_shader_owners_by_library[cs->library_key];
			++owners;
		}
		shader = cs;
	} else {
		MDRenderShader *rs = new MDRenderShader(
				shader_name,
				uniform_sets,
				mtl_reflection_data.needs_view_mask_buffer(),
				mtl_reflection_data.uses_argument_buffers(),
				libraries[RDD::ShaderStage::SHADER_STAGE_VERTEX],
				libraries[RDD::ShaderStage::SHADER_STAGE_FRAGMENT]);
		rs->fragment_output_mask = refl.fragment_output_mask;
		rs->has_msl_fragment_color_output = mtl_reflection_data.has_msl_fragment_color_output();
		rs->needs_debug_logging = mtl_reflection_data.needs_debug_logging();
		rs->frag_is_position_invariant = frag_is_position_invariant;
		rs->frag_disable_fast_math = frag_disable_fast_math;
		rs->msl_version = mtl_reflection_data.msl_version;
		if (rs->has_msl_fragment_color_output || mtl_reflection_data.uses_framebuffer_fetch()) {
			rs->frag_compressed_code = frag_compressed_code;
			rs->frag_code_compression_flags = frag_code_compression_flags;
			rs->frag_code_decompressed_size = frag_code_decompressed_size;
			rs->frag_source_size = frag_source_size;
			if (!rs->frag_compressed_code.is_empty()) {
				MutexLock lock(frag_compressed_shaders_mutex);
				frag_compressed_shaders.insert(rs);
			}
		}
		shader = rs;
	}

	shader->uses_framebuffer_fetch = mtl_reflection_data.uses_framebuffer_fetch();
	shader->push_constants.stage_binding = mtl_reflection_data.push_constant_binding;
	shader->push_constants.size = refl.push_constant_size;
	shader->dynamic_offset_layout = dynamic_offset_layout;

	return RDD::ShaderID(shader);
}

bool RenderingDeviceDriverMetal::shader_retire_ready_nonblocking(ShaderID p_shader) const {
	if (!p_shader) {
		return false;
	}
	const auto *shader = reinterpret_cast<MDShader *>(p_shader.id);
	if (const auto *compute_shader = dynamic_cast<const MDComputeShader *>(shader)) {
		MutexLock lock(pipeline_state_cache_mutex);
		return compute_shader->cached_unspecialized_pso.get() != nullptr ||
				(compute_shader->kernel && compute_shader->kernel->retire_ready_nonblocking());
	}
	if (const auto *render_shader = dynamic_cast<const MDRenderShader *>(shader)) {
		MutexLock lock(pipeline_state_cache_mutex);
		return render_shader->modules_destroyed ||
				(render_shader->vert && render_shader->frag &&
						render_shader->vert->retire_ready_nonblocking() && render_shader->frag->retire_ready_nonblocking());
	}
	return false;
}

void RenderingDeviceDriverMetal::shader_free(ShaderID p_shader) {
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDShader *obj = (MDShader *)p_shader.id;
	SHA256Digest evicted_compute_key;
	bool should_evict_compute_pso = false;
	{
		MutexLock lock(pipeline_state_cache_mutex);
		LocalVector<RenderPipelineCacheKey> stale_render_keys;
		for (const KeyValue<RenderPipelineCacheKey, RenderPipelineCacheEntry> &kv : render_pso_cache) {
			if (kv.key.shader_id == p_shader.id) {
				stale_render_keys.push_back(kv.key);
			}
		}
		for (const RenderPipelineCacheKey &key : stale_render_keys) {
			render_pso_cache.erase(key);
		}
		LocalVector<RenderPipelineCacheKey> stale_failed_render_keys;
		for (const RenderPipelineCacheKey &key : failed_render_pso_keys) {
			if (key.shader_id == p_shader.id) {
				stale_failed_render_keys.push_back(key);
			}
		}
		for (const RenderPipelineCacheKey &key : stale_failed_render_keys) {
			failed_render_pso_keys.erase(key);
		}
		if (MDComputeShader *cs = dynamic_cast<MDComputeShader *>(obj); cs != nullptr && cs->has_library_key) {
			if (uint32_t *owners = compute_shader_owners_by_library.getptr(cs->library_key)) {
				if (*owners <= 1u) {
					compute_shader_owners_by_library.erase(cs->library_key);
					evicted_compute_key = cs->library_key;
					should_evict_compute_pso = true;
				} else {
					--(*owners);
				}
			}
		}
	}
	if (MDRenderShader *rs = dynamic_cast<MDRenderShader *>(obj); rs != nullptr) {
		MutexLock lock(frag_compressed_shaders_mutex);
		frag_compressed_shaders.erase(rs);
	}
	if (should_evict_compute_pso) {
		evict_compute_pso_for_library(evicted_compute_key);
	}
	delete obj;
}

void RenderingDeviceDriverMetal::shader_destroy_modules(ShaderID p_shader) {
	if (!p_shader) {
		return;
	}
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDShader *shader = reinterpret_cast<MDShader *>(p_shader.id);
	if (MDComputeShader *cs = dynamic_cast<MDComputeShader *>(shader); cs != nullptr) {
		std::shared_ptr<MDLibrary> dropped_kernel;
		{
			MutexLock lock(pipeline_state_cache_mutex);
			dropped_kernel = std::move(cs->kernel);
		}
		if (dropped_kernel) {
			dropped_kernel.reset();
			total_compute_libraries_released.fetch_add(1, std::memory_order_relaxed);
		}
	} else if (MDRenderShader *rs = dynamic_cast<MDRenderShader *>(shader); rs != nullptr) {
		std::shared_ptr<MDLibrary> dropped_vert;
		std::shared_ptr<MDLibrary> dropped_frag;
		LocalVector<std::shared_ptr<MDLibrary>> dropped_remapped_libs;
		LocalVector<MDRenderShader::RemappedFragCacheItem> dropped_remapped_cache;
		{
			MutexLock lock(pipeline_state_cache_mutex);
			dropped_vert = std::move(rs->vert);
			dropped_frag = std::move(rs->frag);
			rs->modules_destroyed = true;
		}
		{
			MutexLock shader_lock(rs->remapped_frag_mutex);
			rs->frag_compressed_code.clear();
			rs->frag_code_decompressed_size = 0;
			rs->frag_source_size = 0;
			dropped_remapped_libs = std::move(rs->remapped_frag_libs);
			dropped_remapped_cache = std::move(rs->remapped_frag_slot_cache);
		}
		dropped_vert.reset();
		dropped_frag.reset();
		dropped_remapped_cache.clear();
		dropped_remapped_libs.clear();
	}
}

/*********************/
/**** UNIFORM SET ****/
/*********************/

RDD::UniformSetID RenderingDeviceDriverMetal::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	//p_linear_pool_index = -1; // TODO:? Linear pools not implemented or not supported by API backend.
	last_uniform_set_create_error = OK;

	MDShader *shader = (MDShader *)(p_shader.id);
	ERR_FAIL_INDEX_V_MSG(p_set_index, shader->sets.size(), UniformSetID(), "Set index out of range");
	const UniformSet &shader_set = shader->sets.get(p_set_index);
	ERR_FAIL_COND_V(p_uniforms.size() != shader_set.uniforms.size(), UniformSetID());
	MDUniformSet *set = memnew(MDUniformSet);
	// Determine if there are any dynamic uniforms in this set.
	bool is_dynamic = !shader_set.dynamic_uniforms.is_empty();

	Vector<uint8_t> arg_buffer_data;

	if (device_properties->features.argument_buffers_supported()) {
		if (arg_buffer_data.resize(shader_set.buffer_size) != OK) {
			memdelete(set);
			ERR_FAIL_V(UniformSetID());
		}
		arg_buffer_data.fill(0);

		// If argument buffers are enabled, we have already verified availability, so we can skip the runtime check.
		GODOT_CLANG_WARNING_PUSH_AND_IGNORE("-Wunguarded-availability-new")
		uint64_t *ptr = (uint64_t *)arg_buffer_data.ptrw();

		HashMap<MTL::Resource *, StageResourceUsage, HashMapHasherDefault> bound_resources;
		auto add_usage = [&bound_resources](MTL::Resource *res, BitField<RDD::ShaderStage> stage, MTL::ResourceUsage usage) {
			StageResourceUsage *sru = bound_resources.getptr(res);
			if (sru == nullptr) {
				sru = &bound_resources.insert(res, ResourceUnused)->value;
			}
			if (stage.has_flag(RDD::SHADER_STAGE_VERTEX_BIT)) {
				*sru |= stage_resource_usage(RDD::SHADER_STAGE_VERTEX, usage);
			}
			if (stage.has_flag(RDD::SHADER_STAGE_FRAGMENT_BIT)) {
				*sru |= stage_resource_usage(RDD::SHADER_STAGE_FRAGMENT, usage);
			}
			if (stage.has_flag(RDD::SHADER_STAGE_COMPUTE_BIT)) {
				*sru |= stage_resource_usage(RDD::SHADER_STAGE_COMPUTE, usage);
			}
		};
#define ADD_USAGE(res, stage, usage) \
	if (sync_mode == HazardTracking) { \
		add_usage(res, stage, usage); \
	}

		// Ensure the argument buffer exists for this set as some shader pipelines may
		// have been generated with argument buffers enabled.
		for (uint32_t i = 0; i < p_uniforms.size(); i += 1) {
			const BoundUniform &uniform = p_uniforms[i];
			const UniformInfo &ui = shader_set.uniforms[i];
			const UniformInfo::Indexes &idx = ui.arg_buffer;
			if (shader_set.buffer_sizes.resource_count != 0 &&
					(uniform.type == UNIFORM_TYPE_STORAGE_BUFFER || uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER || uniform.is_dynamic())) {
				const BufferInfo *buffer = (const BufferInfo *)uniform.ids[0].id;
				if (!shader_set.buffer_sizes.write_length(ptr, idx.buffer, buffer->logical_size)) {
					memdelete(set);
					ERR_FAIL_V_MSG(UniformSetID(), "Metal descriptor byte length exceeds the size-table ABI.");
				}
			}

			switch (uniform.type) {
				case UNIFORM_TYPE_SAMPLER: {
					size_t count = uniform.ids.size();
					for (size_t j = 0; j < count; j += 1) {
						MTL::SamplerState *sampler = reinterpret_cast<MTL::SamplerState *>(uniform.ids[j].id);
						*(MTL::ResourceID *)(ptr + idx.sampler + j) = sampler->gpuResourceID();
					}
				} break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					uint32_t count = uniform.ids.size() / 2;
					for (uint32_t j = 0; j < count; j += 1) {
						MTL::SamplerState *sampler = reinterpret_cast<MTL::SamplerState *>(uniform.ids[j * 2 + 0].id);
						MTL::Texture *texture = ((TextureInfo *)uniform.ids[j * 2 + 1].id)->texture.get();
						*(MTL::ResourceID *)(ptr + idx.texture + j) = texture->gpuResourceID();
						*(MTL::ResourceID *)(ptr + idx.sampler + j) = sampler->gpuResourceID();

						ADD_USAGE(texture, ui.active_stages, ui.usage);
					}
				} break;
				case UNIFORM_TYPE_TEXTURE: {
					size_t count = uniform.ids.size();
					for (size_t j = 0; j < count; j += 1) {
						MTL::Texture *texture = ((TextureInfo *)uniform.ids[j].id)->texture.get();
						*(MTL::ResourceID *)(ptr + idx.texture + j) = texture->gpuResourceID();

						ADD_USAGE(texture, ui.active_stages, ui.usage);
					}
				} break;
				case UNIFORM_TYPE_IMAGE: {
					size_t count = uniform.ids.size();
					for (size_t j = 0; j < count; j += 1) {
						MTL::Texture *texture = ((TextureInfo *)uniform.ids[j].id)->texture.get();
						*(MTL::ResourceID *)(ptr + idx.texture + j) = texture->gpuResourceID();
						ADD_USAGE(texture, ui.active_stages, ui.usage);

						if (idx.buffer != UINT32_MAX) {
							// Emulated atomic image access.
							MTL::Texture *parent = texture->parentTexture();
							MTL::Buffer *buffer = (parent ? parent : texture)->buffer();
							*(MTLGPUAddress *)(ptr + idx.buffer + j) = buffer->gpuAddress();

							ADD_USAGE(buffer, ui.active_stages, ui.usage);
						}
					}
				} break;
				case UNIFORM_TYPE_TEXTURE_BUFFER: {
					ERR_PRINT("not implemented: UNIFORM_TYPE_TEXTURE_BUFFER");
				} break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
					ERR_PRINT("not implemented: UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER");
				} break;
				case UNIFORM_TYPE_IMAGE_BUFFER: {
					CRASH_NOW_MSG("not implemented: UNIFORM_TYPE_IMAGE_BUFFER");
				} break;
				case UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
					auto *as = (MDAccelerationStructure *)uniform.ids[0].id;
					*(MTL::ResourceID *)(ptr + idx.buffer) = as->resource->gpuResourceID();
				} break;
				case UNIFORM_TYPE_STORAGE_BUFFER:
				case UNIFORM_TYPE_UNIFORM_BUFFER: {
					const BufferInfo *buffer = (const BufferInfo *)uniform.ids[0].id;
					*(MTLGPUAddress *)(ptr + idx.buffer) = buffer->buffer.get()->gpuAddress();

					ADD_USAGE(buffer->buffer.get(), ui.active_stages, ui.usage);
				} break;
				case UNIFORM_TYPE_INPUT_ATTACHMENT: {
					if (shader->uses_framebuffer_fetch) {
						break;
					}
					size_t count = uniform.ids.size();
					for (size_t j = 0; j < count; j += 1) {
						MTL::Texture *texture = ((TextureInfo *)uniform.ids[j].id)->texture.get();
						*(MTL::ResourceID *)(ptr + idx.texture + j) = texture->gpuResourceID();

						ADD_USAGE(texture, ui.active_stages, ui.usage);
					}
				} break;
				case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
				case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
					// Encode the base GPU address (frame 0); it will be updated at bind time.
					const MetalBufferDynamicInfo *buffer = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
					*(MTLGPUAddress *)(ptr + idx.buffer) = buffer->buffer.get()->gpuAddress();

					ADD_USAGE(buffer->buffer.get(), ui.active_stages, ui.usage);
				} break;
				default: {
					DEV_ASSERT(false);
				}
			}
		}

#undef ADD_USAGE

		if (sync_mode == HazardTracking) {
			for (const KeyValue<MTL::Resource *, StageResourceUsage> &keyval : bound_resources) {
				ResourceVector *resources = set->usage_to_resources.getptr(keyval.value);
				if (resources == nullptr) {
					resources = &set->usage_to_resources.insert(keyval.value, ResourceVector())->value;
				}
				int64_t pos = resources->span().bisect(keyval.key, true);
				if (pos == resources->size() || (*resources)[pos] != keyval.key) {
					resources->insert(pos, keyval.key);
				}
			}
		}

		if (!is_dynamic) {
			const bool unified_shared = device->hasUnifiedMemory();
			MTL::Buffer *arena_buf = nullptr;
			uint32_t arena_off = 0;
			uint16_t arena_bucket = UINT16_MAX;
			uint16_t arena_chunk = 0;
			if (unified_shared && _arg_buffer_arena.allocate(shader_set.buffer_size, allocator, base_hazard_tracking, _enable_debug_labels, arena_buf, arena_off, arena_bucket, arena_chunk)) {
				if (shader_set.buffer_sizes.resource_count != 0 &&
						!shader_set.buffer_sizes.write_address(arg_buffer_data.ptrw(), arena_buf->gpuAddress(), arena_off)) {
					_arg_buffer_arena.release(arena_bucket, arena_chunk, arena_off, next_native_call_serial.load(std::memory_order_acquire));
					memdelete(set);
					ERR_FAIL_V_MSG(UniformSetID(), "Metal buffer-size table address overflow.");
				}
				set->arg_buffer_ptr = arena_buf;
				set->arg_buffer_offset = arena_off;
				set->arg_arena_bucket = arena_bucket;
				set->arg_arena_chunk = arena_chunk;
				if (!arg_buffer_data.is_empty()) {
					memcpy(static_cast<uint8_t *>(arena_buf->contents()) + arena_off, arg_buffer_data.ptr(), arg_buffer_data.size());
				}
			} else {
				const uint32_t alloc_size = MAX(shader_set.buffer_size, 64u);
				const MTL::ResourceOptions storage_opts = unified_shared
						? (MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined)
						: MTL::ResourceStorageModePrivate;
				set->arg_buffer = allocator->new_buffer(alloc_size, base_hazard_tracking | storage_opts);
				if (!set->arg_buffer.buffer) {
					memdelete(set);
					ERR_FAIL_V_MSG(UniformSetID(), "Failed to allocate Metal argument buffer.");
				}
				if (shader_set.buffer_sizes.resource_count != 0 &&
						!shader_set.buffer_sizes.write_address(arg_buffer_data.ptrw(), set->arg_buffer.buffer->gpuAddress())) {
					allocator->free_buffer(set->arg_buffer);
					memdelete(set);
					ERR_FAIL_V_MSG(UniformSetID(), "Metal buffer-size table address overflow.");
				}
				set->arg_buffer_ptr = set->arg_buffer.buffer.get();
				set->arg_buffer_offset = 0;
				set->arg_arena_bucket = UINT16_MAX;
				if (_enable_debug_labels) {
					char label[64];
					snprintf(label, sizeof(label), "Uniform Set %u", p_set_index);
					set->arg_buffer.buffer->setLabel(NS::String::string(label, NS::UTF8StringEncoding));
				}
				if (!arg_buffer_data.is_empty()) {
					if (unified_shared) {
						memcpy(set->arg_buffer.buffer->contents(), arg_buffer_data.ptr(), arg_buffer_data.size());
					} else {
						const Error copy_error = _copy_queue_copy_to_buffer(arg_buffer_data, set->arg_buffer.buffer.get());
						if (copy_error != OK) {
							// Refusal happens before this destination is encoded. Any earlier
							// flushed prefix remains in the original Frame completion reports.
							last_uniform_set_create_error = copy_error;
							allocator->free_buffer(set->arg_buffer);
							memdelete(set);
							return UniformSetID();
						}
					}
				}
			}
		} else {
			// Store the arg buffer data for dynamic uniform sets.
			// It will be copied and updated at bind time.
			set->arg_buffer_data = arg_buffer_data;
		}

		GODOT_CLANG_WARNING_POP
	}
	const bool retain_uniforms = !device_properties->features.argument_buffers_supported() || !shader->uses_argument_buffers || is_dynamic;
	if (retain_uniforms) {
		Vector<BoundUniform> bound_uniforms;
		bound_uniforms.resize(p_uniforms.size());
		for (uint32_t i = 0; i < p_uniforms.size(); i += 1) {
			bound_uniforms.write[i] = p_uniforms[i];
			if (p_uniforms[i].type == UNIFORM_TYPE_ACCELERATION_STRUCTURE) {
				set->acceleration_structures.push_back((MDAccelerationStructure *)p_uniforms[i].ids[0].id);
			}
		}
		set->uniforms = bound_uniforms;
	} else {
		for (uint32_t i = 0; i < p_uniforms.size(); i += 1) {
			if (p_uniforms[i].type == UNIFORM_TYPE_ACCELERATION_STRUCTURE) {
				set->acceleration_structures.push_back((MDAccelerationStructure *)p_uniforms[i].ids[0].id);
			}
		}
	}

	return UniformSetID(set);
}

bool RenderingDeviceDriverMetal::MDArgBufferArena::allocate(uint32_t p_size, MetalAllocator *p_allocator, MTL::ResourceOptions p_base_hazard_tracking, bool p_debug_labels, MTL::Buffer *&r_buffer, uint32_t &r_offset, uint16_t &r_bucket, uint16_t &r_chunk) {
	const uint32_t req_size = round_up_to_alignment(MAX(p_size, 64u), min_align);
	if (req_size > BUCKET_SIZES[BUCKET_COUNT - 1]) {
		r_bucket = UINT16_MAX;
		return false;
	}
	uint16_t bucket = 0;
	while (bucket < BUCKET_COUNT && BUCKET_SIZES[bucket] < req_size) {
		bucket++;
	}
	const uint32_t slot_size = round_up_to_alignment(BUCKET_SIZES[bucket], min_align);
	if (slot_size > BUCKET_SIZES[BUCKET_COUNT - 1]) {
		r_bucket = UINT16_MAX;
		return false;
	}

	MutexLock lock(mutex);
	LocalVector<FreeSlot> &fl = free_lists[bucket];
	if (!fl.is_empty()) {
		const FreeSlot slot = fl[fl.size() - 1];
		fl.remove_at(fl.size() - 1);
		Chunk &c = chunks[slot.chunk_index];
		DEV_ASSERT(c.buffer.buffer.get() != nullptr);
		c.live_count++;
		c.empty_epoch = 0;
		c.empty_serial = 0;
		r_buffer = c.buffer.buffer.get();
		r_offset = slot.offset;
		r_bucket = bucket;
		r_chunk = slot.chunk_index;
		return true;
	}

	uint32_t reuse_idx = UINT32_MAX;
	for (uint32_t ci = 0; ci < chunks.size(); ci++) {
		Chunk &c = chunks[ci];
		if (!c.buffer.buffer) {
			if (reuse_idx == UINT32_MAX) {
				reuse_idx = ci;
			}
			continue;
		}
		const uint32_t aligned_head = round_up_to_alignment(c.head, min_align);
		if (aligned_head <= c.capacity && slot_size <= c.capacity - aligned_head) {
			c.head = aligned_head + slot_size;
			c.live_count++;
			c.empty_epoch = 0;
			c.empty_serial = 0;
			r_buffer = c.buffer.buffer.get();
			r_offset = aligned_head;
			r_bucket = bucket;
			r_chunk = static_cast<uint16_t>(ci);
			return true;
		}
	}

	if (reuse_idx == UINT32_MAX && chunks.size() >= UINT16_MAX) {
		r_bucket = UINT16_MAX;
		return false;
	}

	const uint32_t aligned_needed = round_up_to_alignment(slot_size, min_align);
	const uint32_t alloc_chunk_size = MAX(chunk_size, aligned_needed);
	Chunk new_chunk;
	new_chunk.buffer = p_allocator->new_buffer(alloc_chunk_size, p_base_hazard_tracking | MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined);
	if (!new_chunk.buffer.buffer) {
		r_bucket = UINT16_MAX;
		return false;
	}
	if (p_debug_labels) {
		new_chunk.buffer.buffer->setLabel(MTLSTR("Argument Buffer Arena"));
	}
	new_chunk.head = slot_size;
	new_chunk.capacity = alloc_chunk_size;
	new_chunk.live_count = 1;
	new_chunk.empty_epoch = 0;
	new_chunk.empty_serial = 0;
	uint16_t chunk_idx = 0;
	if (reuse_idx != UINT32_MAX) {
		chunk_idx = static_cast<uint16_t>(reuse_idx);
		chunks[reuse_idx] = std::move(new_chunk);
	} else {
		chunk_idx = static_cast<uint16_t>(chunks.size());
		chunks.push_back(std::move(new_chunk));
	}
	r_buffer = chunks[chunk_idx].buffer.buffer.get();
	r_offset = 0;
	r_bucket = bucket;
	r_chunk = chunk_idx;
	return true;
}

void RenderingDeviceDriverMetal::MDArgBufferArena::release(uint16_t p_bucket, uint16_t p_chunk, uint32_t p_offset, uint64_t p_current_serial) {
	if (p_bucket >= BUCKET_COUNT) {
		return;
	}
	MutexLock lock(mutex);
	if (p_chunk < chunks.size() && chunks[p_chunk].buffer.buffer) {
		Chunk &c = chunks[p_chunk];
		if (c.live_count > 0) {
			c.live_count--;
		}
		if (c.live_count == 0) {
			c.empty_epoch = idle_epoch;
			c.empty_serial = p_current_serial;
		}
		free_lists[p_bucket].push_back({ p_chunk, p_offset });
	}
}

void RenderingDeviceDriverMetal::MDArgBufferArena::trim_idle(MetalAllocator *p_allocator, uint64_t p_min_idle_epochs, uint64_t p_min_inflight_serial, uint64_t p_snapshot_next_serial, bool p_all_gpu_idle) {
	LocalVector<MetalBuffer> to_free;
	{
		MutexLock lock(mutex);
		const uint64_t epoch = ++idle_epoch;
		if (p_allocator == nullptr || chunks.is_empty()) {
			return;
		}
		LocalVector<uint8_t> reclaimed;
		bool any_reclaimed = false;
		for (uint32_t ci = 0; ci < chunks.size(); ci++) {
			Chunk &c = chunks[ci];
			if (!c.buffer.buffer || c.live_count != 0) {
				continue;
			}
			if (epoch < c.empty_epoch || (epoch - c.empty_epoch) < p_min_idle_epochs) {
				continue;
			}
			// Reject any chunk emptied after the GPU-state snapshot was taken (TOCTOU guard)
			// or while any command buffer submitted up to and including the frame when this
			// chunk became empty could still be in flight on the GPU.
			if (c.empty_serial > p_snapshot_next_serial) {
				continue;
			}
			if (!p_all_gpu_idle && p_min_inflight_serial <= c.empty_serial) {
				continue;
			}
			if (!any_reclaimed) {
				reclaimed.resize_initialized(chunks.size());
				any_reclaimed = true;
			}
			reclaimed[ci] = 1;
			to_free.push_back(std::move(c.buffer));
			c.buffer = MetalBuffer();
			c.head = 0;
			c.capacity = 0;
			c.empty_epoch = 0;
			c.empty_serial = 0;
		}
		if (any_reclaimed) {
			for (uint32_t b = 0; b < BUCKET_COUNT; b++) {
				LocalVector<FreeSlot> &fl = free_lists[b];
				uint32_t write_idx = 0;
				for (uint32_t i = 0; i < fl.size(); i++) {
					const FreeSlot &slot = fl[i];
					if (slot.chunk_index < reclaimed.size() && reclaimed[slot.chunk_index] != 0) {
						continue;
					}
					if (write_idx != i) {
						fl[write_idx] = slot;
					}
					write_idx++;
				}
				fl.resize(write_idx);
			}
		}
	}
	if (!to_free.is_empty()) {
		NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		for (MetalBuffer &buf : to_free) {
			p_allocator->free_buffer(buf);
		}
	}
}

void RenderingDeviceDriverMetal::_trim_arg_buffer_arena_idle() {
	if (allocator == nullptr) {
		return;
	}
	uint64_t snapshot_next_serial = 0;
	uint64_t min_inflight_serial = 0;
	bool all_gpu_idle = false;
	{
		MutexLock lock(completion_records_mutex);
		if (open_command_buffers.load(std::memory_order_acquire) != 0u ||
				submitting_command_buffers.load(std::memory_order_acquire) != 0u) {
			// Skip trimming and do not advance idle_epoch while any command buffer is
			// open/recording or mid-submission (between serial reservation and
			// completion-record registration).
			return;
		}
		snapshot_next_serial = next_native_call_serial.load(std::memory_order_acquire);
		min_inflight_serial = snapshot_next_serial;
		all_gpu_idle = true;
		for (const CompletionRecord *record : completion_records) {
			if (record != nullptr && !record->completed.load(std::memory_order_acquire)) {
				all_gpu_idle = false;
				if (record->serial < min_inflight_serial) {
					min_inflight_serial = record->serial;
				}
			}
		}
	}
	const uint64_t min_idle_epochs = tight_4gb_ios ? 2u : MAX(uint64_t(_frame_count) + 1u, 4u);
	_arg_buffer_arena.trim_idle(allocator, min_idle_epochs, min_inflight_serial, snapshot_next_serial, all_gpu_idle);
}

void RenderingDeviceDriverMetal::MDArgBufferArena::clear(MetalAllocator *p_allocator) {
	MutexLock lock(mutex);
	for (uint32_t b = 0; b < BUCKET_COUNT; b++) {
		free_lists[b].clear();
	}
	if (p_allocator != nullptr) {
		for (uint32_t i = 0; i < chunks.size(); i++) {
			if (chunks[i].buffer.buffer) {
				p_allocator->free_buffer(chunks[i].buffer);
			}
		}
	}
	chunks.clear();
}

void RenderingDeviceDriverMetal::uniform_set_free(UniformSetID p_uniform_set) {
	NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDUniformSet *obj = (MDUniformSet *)p_uniform_set.id;
	if (obj->arg_arena_bucket != UINT16_MAX) {
		_arg_buffer_arena.release(obj->arg_arena_bucket, obj->arg_arena_chunk, obj->arg_buffer_offset, next_native_call_serial.load(std::memory_order_acquire));
	} else if (obj->arg_buffer.buffer) {
		allocator->free_buffer(obj->arg_buffer);
	}
	memdelete(obj);
}

uint32_t RenderingDeviceDriverMetal::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	const MDShader *shader = (const MDShader *)p_shader.id;
	const DynamicOffsetLayout layout = shader->dynamic_offset_layout;

	if (layout.is_empty()) {
		return 0u;
	}

	uint32_t mask = 0u;

	for (uint32_t i = 0; i < p_set_count; i++) {
		const uint32_t index = p_first_set_index + i;
		uint32_t shift = layout.get_offset_index_shift(index);
		const uint32_t count = layout.get_count(index);
		DEV_ASSERT(shader->sets[index].dynamic_uniforms.size() == count);
		if (count == 0) {
			continue;
		}

		const MDUniformSet *usi = (const MDUniformSet *)p_uniform_sets[i].id;
		for (uint32_t uniform_index : shader->sets[index].dynamic_uniforms) {
			const RDD::BoundUniform &uniform = usi->uniforms[uniform_index];
			DEV_ASSERT(uniform.is_dynamic());
			const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
			mask |= buf_info->frame_index() << shift;
			shift += 4u;
		}
	}

	return mask;
}

void RenderingDeviceDriverMetal::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
}

#pragma mark - Transfer

void RenderingDeviceDriverMetal::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->clear_buffer(p_buffer, p_offset, p_size);
}

void RenderingDeviceDriverMetal::command_clear_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchClear> p_clears) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->clear_buffer_batch(p_clears);
}

void RenderingDeviceDriverMetal::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->copy_buffer(p_src_buffer, p_dst_buffer, p_regions);
}

void RenderingDeviceDriverMetal::command_copy_buffer_batch(CommandBufferID p_cmd_buffer, VectorView<BufferBatchCopy> p_copies) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->copy_buffer_batch(p_copies);
}

bool RenderingDeviceDriverMetal::supports_compute_batch_transfers() const {
	static const bool compute_clear_disabled = (OS::get_singleton() != nullptr && OS::get_singleton()->get_environment("ANGE_VFX_DISABLE_METAL_COMPUTE_CLEAR") == "1");
	return !compute_clear_disabled &&
			sync_mode == SyncMode::Barriers &&
			device_properties != nullptr &&
			device_properties->features.supports_gpu_address;
}

bool RenderingDeviceDriverMetal::command_wave_status_gather(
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
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	return cmd->wave_status_gather(
			p_dst_status_buffer,
			p_dst_slot_byte_offset,
			p_wave_exec_seq,
			p_fault_count,
			p_gate_count,
			p_count_count,
			p_gathers,
			p_completion_callback,
			p_completion_userdata);
}

bool RenderingDeviceDriverMetal::command_wave_status_gather_batch(
		CommandBufferID p_cmd_buffer,
		VectorView<WaveStatusGatherBatchItem> p_items,
		VectorView<WaveStatusGatherDesc> p_all_gathers) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	return cmd->wave_status_gather_batch(p_items, p_all_gathers);
}

bool RenderingDeviceDriverMetal::supports_particles_external_guard_fused_batch() const {
	const char *disable_env = std::getenv("ANGE_VFX_DISABLE_METAL_GUARD_FUSED_BATCH");
	if (unlikely(disable_env != nullptr && disable_env[0] == '1')) {
		return false;
	}
	if (sync_mode != SyncMode::Barriers ||
			device_properties == nullptr ||
			!device_properties->features.supports_gpu_address) {
		return false;
	}
	return const_cast<RenderingDeviceDriverMetal *>(this)->get_particles_external_guard_fused_batch_pipeline() != nullptr;
}

void RenderingDeviceDriverMetal::command_particles_external_guard_fused_batch(CommandBufferID p_cmd_buffer, VectorView<ParticlesExternalGuardFusedDesc> p_descs, bool p_any_host_visible_dst) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->particles_external_guard_fused_batch(p_descs, p_any_host_visible_dst);
}

void RenderingDeviceDriverMetal::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->copy_texture(p_src_texture, p_dst_texture, p_regions);
}

void RenderingDeviceDriverMetal::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->resolve_texture(p_src_texture, p_src_texture_layout, p_src_layer, p_src_mipmap, p_dst_texture, p_dst_texture_layout, p_dst_layer, p_dst_mipmap);
}

void RenderingDeviceDriverMetal::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->clear_color_texture(p_texture, p_texture_layout, p_color, p_subresources);
}

void RenderingDeviceDriverMetal::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->clear_depth_stencil_texture(p_texture, p_texture_layout, p_depth, p_stencil, p_subresources);
}

void RenderingDeviceDriverMetal::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->copy_buffer_to_texture(p_src_buffer, p_dst_texture, p_regions);
}

void RenderingDeviceDriverMetal::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	MDCommandBufferBase *cmd = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cmd->copy_texture_to_buffer(p_src_texture, p_dst_buffer, p_regions);
}

#pragma mark - Pipeline

void RenderingDeviceDriverMetal::pipeline_free(PipelineID p_pipeline_id) {
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDPipeline *obj = (MDPipeline *)(p_pipeline_id.id);
	delete obj;
}

// ----- BINDING -----

void RenderingDeviceDriverMetal::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_dst_first_index, VectorView<uint32_t> p_data) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->encode_push_constant_data(p_shader, p_data);
}

// ----- CACHE -----

static String _resolve_persistent_metal_cache_base_dir() {
	String base_dir = OS::get_singleton()->get_environment("ANGE_SHADER_CACHE_DIR");
	if (!base_dir.is_empty()) {
		return base_dir;
	}
#if defined(IOS_ENABLED)
	base_dir = OS::get_singleton()->get_cache_path();
	if (!base_dir.is_empty()) {
		return base_dir;
	}
#endif
	base_dir = OS::get_singleton()->get_user_data_dir();
#ifdef __APPLE__
	if (base_dir.is_empty() || base_dir.contains("ange_test_") || base_dir.contains("godot_home")) {
		long buf_size = sysconf(_SC_GETPW_R_SIZE_MAX);
		if (buf_size <= 0 || buf_size > 65536) {
			buf_size = 4096;
		}
		Vector<char> pw_buf;
		pw_buf.resize(buf_size);
		struct passwd pwd = {};
		struct passwd *result = nullptr;
		if (::getpwuid_r(::getuid(), &pwd, pw_buf.ptrw(), static_cast<size_t>(buf_size), &result) == 0 &&
				result != nullptr && result->pw_dir != nullptr && result->pw_dir[0] != '\0') {
			return String::utf8(result->pw_dir).path_join("Library/Caches/ANGE");
		}
	}
#endif
	return base_dir;
}

String RenderingDeviceDriverMetal::compute_pipeline_cache_fingerprint(const String &p_device_name, uint32_t p_api_major, uint32_t p_api_minor) {
	if (OS *os = OS::get_singleton()) {
		String env_fp = os->get_environment("ANGE_METAL_CACHE_FINGERPRINT").strip_edges();
		if (!env_fp.is_empty()) {
			String clean = env_fp.validate_filename().replace_char(' ', '_').replace_char('.', '_').to_lower();
			if (clean.length() > 32) {
				clean = clean.substr(0, 32);
			}
			if (!clean.is_empty()) {
				return clean;
			}
		}
	}
	uint64_t hash = 14695981039346656037ull;
	auto mix_bytes = [&hash](const uint8_t *p_data, size_t p_len) {
		for (size_t i = 0; i < p_len; ++i) {
			hash ^= static_cast<uint64_t>(p_data[i]);
			hash *= 1099511628211ull;
		}
	};
	const char *build_str = GODOT_VERSION_FULL_BUILD;
	if (build_str != nullptr) {
		mix_bytes(reinterpret_cast<const uint8_t *>(build_str), strlen(build_str));
	}
	CharString dev_utf8 = p_device_name.utf8();
	mix_bytes(reinterpret_cast<const uint8_t *>(dev_utf8.get_data()), static_cast<size_t>(dev_utf8.length()));
	const uint32_t api_ver[2] = { p_api_major, p_api_minor };
	mix_bytes(reinterpret_cast<const uint8_t *>(api_ver), sizeof(api_ver));
#ifdef __APPLE__
	// Include OS build version (`kern.osversion`) so iOS/macOS OTA updates
	// invalidate and prune stale MTLBinaryArchive caches cleanly, without
	// hashing the Mach-O LC_UUID (which would invalidate caches across identical
	// re-links/re-signs).
	char os_build[64] = {};
	size_t os_build_len = sizeof(os_build) - 1;
	if (sysctlbyname("kern.osversion", os_build, &os_build_len, nullptr, 0) == 0 && os_build_len > 0) {
		mix_bytes(reinterpret_cast<const uint8_t *>(os_build), os_build_len);
	}
#endif
	char buf[20];
	snprintf(buf, sizeof(buf), "b%016llx", static_cast<unsigned long long>(hash));
	return String::utf8(buf);
}

String RenderingDeviceDriverMetal::_pipeline_cache_fingerprint() const {
	return compute_pipeline_cache_fingerprint(context_device.name, capabilities.version_major, capabilities.version_minor);
}

#ifdef TESTS_ENABLED
String metal_compute_pipeline_cache_fingerprint(const String &p_device_name, uint32_t p_api_major, uint32_t p_api_minor) {
	return RenderingDeviceDriverMetal::compute_pipeline_cache_fingerprint(p_device_name, p_api_major, p_api_minor);
}
#endif

String RenderingDeviceDriverMetal::_make_archive_temp_path(const String &p_cache_path) const {
	const int pid = OS::get_singleton() != nullptr ? OS::get_singleton()->get_process_id() : 0;
	return p_cache_path + vformat(".%d.%s.tmp", pid, String::num_uint64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this))));
}

bool RenderingDeviceDriverMetal::compute_archive_should_reopen(
		PipelineCacheMode p_mode,
		bool p_released_after_warmup,
		bool p_ram_released,
		uint32_t p_ram_released_frame,
		uint32_t p_current_frame,
		uint32_t p_cooldown_frames,
		bool p_enable_disk) {
	if (p_mode == PipelineCacheMode::DISABLED) {
		return false;
	}
	// Permanent post-warmup release (RELEASE_AFTER_WARMUP) must always be respected,
	// even when callers pass p_enable_disk == true (e.g. shader_prewarm_container_async),
	// so tight 4 GB iOS never thrashes open/drop every frame.
	if (p_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP && p_released_after_warmup) {
		return false;
	}
	// Transient RAM release (pipeline_cache_release_ram()) avoids reopening on passive
	// per-draw probes and enforces a wrap-safe frame cooldown before explicit disk-backed reopens.
	if (p_ram_released) {
		if (!p_enable_disk) {
			return false;
		}
		if ((p_current_frame - p_ram_released_frame) < p_cooldown_frames) {
			return false;
		}
	}
	return true;
}

uint32_t RenderingDeviceDriverMetal::select_archive_write_layer_index(
		const bool *p_layer_exists,
		const uint64_t *p_layer_mtimes,
		const bool *p_layer_is_shipped,
		uint32_t p_layer_count,
		bool &r_overflow) {
	r_overflow = false;
	if (p_layer_count == 0u || p_layer_exists == nullptr) {
		return p_layer_count;
	}
	for (uint32_t li = 0; li < p_layer_count; ++li) {
		if (!p_layer_exists[li] && (p_layer_is_shipped == nullptr || !p_layer_is_shipped[li])) {
			return li;
		}
	}
	// All archive layers are occupied. Never silently clobber layer 0 (largest/AOT base),
	// never pick a shipped AOT read-only layer, and never blindly overwrite the newest slot;
	// evict the oldest writable user delta layer (1..layer_count-1) so callers can skip
	// mounting it read-only before replacement. If all writable slots are shipped AOT,
	// return p_layer_count (no-write sentinel).
	r_overflow = true;
	uint32_t victim = p_layer_count;
	uint64_t oldest_mtime = UINT64_MAX;
	for (uint32_t li = 1u; li < p_layer_count; ++li) {
		if (p_layer_is_shipped != nullptr && p_layer_is_shipped[li]) {
			continue;
		}
		const uint64_t mt = p_layer_mtimes != nullptr ? p_layer_mtimes[li] : 0u;
		if (victim == p_layer_count || mt < oldest_mtime) {
			oldest_mtime = mt;
			victim = li;
		}
	}
	return victim;
}

bool RenderingDeviceDriverMetal::rotate_cache_generation_file_non_destructive(const String &p_cache_path, uint64_t p_cap_bytes) {
	if (p_cache_path.is_empty()) {
		return false;
	}
	const String gen1_path = p_cache_path + ".gen1";
	const bool cur_exists = FileAccess::exists(p_cache_path);
	const bool gen1_exists = FileAccess::exists(gen1_path);
	if (!cur_exists) {
		return gen1_exists;
	}
	const int64_t cur_size = FileAccess::get_size(p_cache_path);
	const bool cur_within_cap = cur_size > 0 && static_cast<uint64_t>(cur_size) <= p_cap_bytes;
	if (!cur_within_cap) {
		// Empty/unreadable or oversized runaway file: preserve any valid .gen1 backup, only drop primary.
		if (gen1_exists) {
			const int64_t gen1_size = FileAccess::get_size(gen1_path);
			if (gen1_size <= 0 || static_cast<uint64_t>(gen1_size) > p_cap_bytes) {
				DirAccess::remove_absolute(gen1_path);
			}
		}
		DirAccess::remove_absolute(p_cache_path);
		return FileAccess::exists(gen1_path);
	}
	// Preserve cached PSOs across rotation by promoting the current valid cache file to .gen1.
	const String swap_tmp = gen1_path + ".rot";
	if (FileAccess::exists(swap_tmp)) {
		DirAccess::remove_absolute(swap_tmp);
	}
	if (DirAccess::rename_absolute(p_cache_path, swap_tmp) != OK) {
		// Do not destroy the active cache file if rename fails.
		return true;
	}
#if !defined(UNIX_ENABLED) && !defined(__APPLE__)
	if (gen1_exists) {
		DirAccess::remove_absolute(gen1_path);
	}
#endif
	if (DirAccess::rename_absolute(swap_tmp, gen1_path) != OK) {
		// Restore primary if final promotion fails.
		DirAccess::rename_absolute(swap_tmp, p_cache_path);
	}
	return FileAccess::exists(gen1_path) || FileAccess::exists(p_cache_path);
}

void RenderingDeviceDriverMetal::_rotate_cache_generation_file(const String &p_cache_path, uint64_t p_cap_bytes) {
	(void)rotate_cache_generation_file_non_destructive(p_cache_path, p_cap_bytes);
}

void RenderingDeviceDriverMetal::_log_pipeline_cache_summary_once(const char *p_phase) {
	if (archive_summary_logged.exchange(true, std::memory_order_acq_rel)) {
		return;
	}
	uint32_t render_layers = 0;
	uint32_t compute_layers = 0;
	{
		MutexLock lock(archive_mutex);
		render_layers = archive_readonly_count;
	}
	{
		MutexLock lock(compute_archive_mutex);
		compute_layers = compute_archive_readonly_count;
	}
	const char *mode_str = "disabled";
	if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) {
		mode_str = "release_after_warmup";
	} else if (pipeline_cache_mode == PipelineCacheMode::PERSIST) {
		mode_str = "persist";
	}
	print_line(vformat("[PSO-Cache][Metal] phase=%s mode=%s render_arc(hits=%d misses=%d disk_bytes=%d layers=%d overflows=%d) compute_arc(hits=%d misses=%d added=%d disk_bytes=%d layers=%d overflows=%d) pso_mem(render=%d/%d compute=%d/%d)",
			String::utf8(p_phase ? p_phase : "unknown"),
			String::utf8(mode_str),
			int64_t(total_render_archive_hits.load(std::memory_order_relaxed)),
			int64_t(total_render_archive_misses.load(std::memory_order_relaxed)),
			int64_t(render_archive_loaded_disk_bytes.load(std::memory_order_relaxed)),
			int(render_layers),
			int64_t(archive_layer_overflows.load(std::memory_order_relaxed)),
			int64_t(total_compute_archive_hits.load(std::memory_order_relaxed)),
			int64_t(total_compute_archive_misses.load(std::memory_order_relaxed)),
			int64_t(total_compute_archive_additions.load(std::memory_order_relaxed)),
			int64_t(compute_archive_loaded_disk_bytes.load(std::memory_order_relaxed)),
			int(compute_layers),
			int64_t(compute_archive_layer_overflows.load(std::memory_order_relaxed)),
			int64_t(render_pso_cache_hits.load(std::memory_order_relaxed)),
			int64_t(render_pso_cache_misses.load(std::memory_order_relaxed)),
			int64_t(compute_pso_cache_hits.load(std::memory_order_relaxed)),
			int64_t(compute_pso_cache_misses.load(std::memory_order_relaxed))));
}

void RenderingDeviceDriverMetal::_rebuild_fresh_render_archive_after_rotation(MTL::BinaryArchive *p_overflowed) {
	if (device == nullptr || archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	NS::SharedPtr<MTL::BinaryArchive> fresh;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *err = nullptr;
		fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &err));
	}
	NS::SharedPtr<MTL::BinaryArchive> replaced;
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		if (archive_recorded_owner == p_overflowed) {
			dropped_entries = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			archive_recorded_owner = nullptr;
			archive_committed_entry_count = 0;
			archive_committed_path = String();
			archive_recorded_overflowed = false;
		}
		if (archive.get() == p_overflowed) {
			replaced = std::move(archive);
			archive = std::move(fresh);
			archive_recorded_owner = archive.get();
			archive_count = archive ? 1u : 0u;
			archive_added_pipelines = 0;
			archive_added_compute_pipelines = 0;
			archive_dirty = false;
			archive_loaded_from_disk = false;
			archive_activity_this_frame = false;
			archive_idle_frames = 0;
			archive_open_frames = 0;
			archive_active.store(static_cast<bool>(archive), std::memory_order_release);
		}
	}
	archive_released_after_warmup.store(false, std::memory_order_release);
	if (replaced || fresh || !dropped_entries.is_empty()) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		replaced.reset();
		fresh.reset();
		dropped_entries.clear();
	}
}

void RenderingDeviceDriverMetal::_rebuild_fresh_compute_archive_after_rotation(MTL::BinaryArchive *p_overflowed) {
	if (device == nullptr || archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	NS::SharedPtr<MTL::BinaryArchive> fresh;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *err = nullptr;
		fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &err));
	}
	MutexLock lock(compute_archive_mutex);
	if (compute_archive.get() == p_overflowed) {
		compute_archive = std::move(fresh);
		compute_archive_known_keys.clear();
		compute_archive_added_pipelines = 0;
		compute_archive_idle_frames = 0;
		compute_archive_open_frames = 0;
		compute_archive_activity_this_frame = false;
		compute_archive_dirty = false;
		compute_archive_loaded_from_disk = false;
		compute_archive_disk_backed = static_cast<bool>(compute_archive) && (compute_archive_write_layer_index < MAX_READONLY_ARCHIVE_LAYERS);
		compute_archive_active.store(static_cast<bool>(compute_archive), std::memory_order_release);
	}
	compute_archive_released_after_warmup.store(false, std::memory_order_release);
}

String RenderingDeviceDriverMetal::_pipeline_get_cache_path() const {
	String base_dir = _resolve_persistent_metal_cache_base_dir();
	String dev_tag = context_device.name.validate_filename().replace_char(' ', '_').to_lower();
	String fp = _pipeline_cache_fingerprint();
	String filename = "pipelines." + dev_tag + "." + fp;
	if (Engine::get_singleton()->is_editor_hint()) {
		filename += ".editor";
	}
	filename += ".cache";
	String metal_dir = base_dir.path_join("metal");
	static std::atomic<bool> pruned_stale_caches{ false };
	if (!pruned_stale_caches.exchange(true, std::memory_order_acq_rel)) {
		Ref<DirAccess> prune_da = DirAccess::open(metal_dir);
		if (prune_da.is_valid()) {
			const String render_prefix = "pipelines." + dev_tag + ".";
			const String compute_prefix = "compute_pipelines." + dev_tag + ".";
			const String render_keep = render_prefix + fp + ".";
			const String compute_keep = compute_prefix + fp + ".";
			prune_da->list_dir_begin();
			String entry = prune_da->get_next();
			while (!entry.is_empty()) {
				if (!prune_da->current_is_dir()) {
					const bool is_render_entry = entry.begins_with(render_prefix);
					const bool is_compute_entry = entry.begins_with(compute_prefix);
					const bool is_old_render = is_render_entry && !entry.begins_with(render_keep);
					const bool is_old_compute = is_compute_entry && !entry.begins_with(compute_keep);
					const bool is_orphan_tmp = (is_render_entry || is_compute_entry) &&
							(entry.ends_with(".tmp") || entry.contains(".tmp.") || entry.ends_with(".rot"));
					// Keep valid current-fingerprint .gen1 backups for non-destructive cache rotation;
					// stale-fingerprint .gen1 files are already removed by is_old_render / is_old_compute.
					if (is_old_render || is_old_compute || is_orphan_tmp) {
						prune_da->remove(entry);
					}
				}
				entry = prune_da->get_next();
			}
			prune_da->list_dir_end();
		}
	}
	return metal_dir.path_join(filename);
}

String RenderingDeviceDriverMetal::_pipeline_get_compute_cache_path() const {
	String base_dir = _resolve_persistent_metal_cache_base_dir();
	String dev_tag = context_device.name.validate_filename().replace_char(' ', '_').to_lower();
	String fp = _pipeline_cache_fingerprint();
	String filename = "compute_pipelines." + dev_tag + "." + fp;
	if (Engine::get_singleton()->is_editor_hint()) {
		filename += ".editor";
	}
	filename += ".cache";
	String metal_dir = base_dir.path_join("metal");
	return metal_dir.path_join(filename);
}

#if TARGET_OS_OSX
String RenderingDeviceDriverMetal::_pipeline_get_air_cache_dir() const {
	return _resolve_persistent_metal_cache_base_dir().path_join("metal").path_join("air");
}

namespace {
struct RenderAirCompileJob {
	RenderingDeviceDriverMetal *driver = nullptr;
	std::shared_ptr<MDLibrary> library;
	Vector<uint8_t> raw_source_bytes;
	MDLibrary::AirCacheSpec spec;
	uint64_t max_dir_bytes = 0;
	std::atomic<bool> *tearing_down = nullptr;
	dispatch_group_t group = nullptr;
};

static bool _has_xcrun_metal_toolchain() {
	static const bool available = (::access("/usr/bin/xcrun", X_OK) == 0);
	return available;
}

static void _run_air_compile_job(void *p_ctx) {
	static dispatch_semaphore_t air_compile_sem = dispatch_semaphore_create(3);
	static std::atomic<uint64_t> air_tmp_seq{ 1 };
	RenderAirCompileJob *j = static_cast<RenderAirCompileJob *>(p_ctx);
	dispatch_group_t grp = j->group;
	auto cleanup_and_exit = [&]() {
		delete j;
		if (grp != nullptr) {
			dispatch_group_leave(grp);
		}
	};
	if (j->tearing_down->load(std::memory_order_acquire) || FileAccess::exists(j->spec.path)) {
		cleanup_and_exit();
		return;
	}
	dispatch_semaphore_wait(air_compile_sem, DISPATCH_TIME_FOREVER);
	if (!j->tearing_down->load(std::memory_order_acquire) && !FileAccess::exists(j->spec.path)) {
		String air_dir = j->spec.path.get_base_dir();
		DirAccess::make_dir_recursive_absolute(air_dir);

		uint64_t existing_bytes = 0;
		Ref<DirAccess> dir = DirAccess::open(air_dir);
		if (dir.is_valid()) {
			dir->list_dir_begin();
			String fname = dir->get_next();
			while (!fname.is_empty()) {
				if (!dir->current_is_dir() && fname.ends_with(".metallib") && !fname.begins_with(".tmp.")) {
					const int64_t fsz = FileAccess::get_size(air_dir.path_join(fname));
					if (fsz > 0) {
						existing_bytes += uint64_t(fsz);
					}
				}
				fname = dir->get_next();
			}
			dir->list_dir_end();
		}

		Vector<uint8_t> src_bytes;
		const bool has_src = !j->raw_source_bytes.is_empty()
				? ((src_bytes = std::move(j->raw_source_bytes)), true)
				: (j->library && j->library->copy_decompressed_source(src_bytes) && !src_bytes.is_empty());
		if (existing_bytes < j->max_dir_bytes && has_src && !src_bytes.is_empty()) {
			const uint64_t seq = air_tmp_seq.fetch_add(1, std::memory_order_relaxed);
			const String prefix = air_dir.path_join(vformat(".tmp.%d.%s", int(::getpid()), String::num_uint64(seq)));
			const String tmp_src = prefix + ".metal";
			const String tmp_out = prefix + ".metallib";

			bool wrote_src = false;
			{
				Ref<FileAccess> sf = FileAccess::open(tmp_src, FileAccess::WRITE);
				if (sf.is_valid()) {
					sf->store_buffer(src_bytes.ptr(), src_bytes.size());
					sf->flush();
					wrote_src = true;
				}
			}
			if (wrote_src && !j->tearing_down->load(std::memory_order_acquire)) {
				const uint32_t msl_maj = j->spec.msl_version / 10000u;
				const uint32_t msl_min = (j->spec.msl_version / 100u) % 100u;
				CharString std_arg = vformat("-std=metal%d.%d", int(msl_maj > 0 ? msl_maj : 3u), int(msl_maj > 0 ? msl_min : 1u)).utf8();
				CharString math_arg = CharString(j->spec.disable_fast_math ? "-fmetal-math-mode=safe" : "-fmetal-math-mode=fast");
				CharString src_arg = tmp_src.utf8();
				CharString out_arg = tmp_out.utf8();

				LocalVector<char *> argv;
				argv.push_back(const_cast<char *>("/usr/bin/xcrun"));
				argv.push_back(const_cast<char *>("-sdk"));
				argv.push_back(const_cast<char *>("macosx"));
				argv.push_back(const_cast<char *>("metal"));
				argv.push_back(const_cast<char *>("-O3"));
				argv.push_back(const_cast<char *>("-Wno-unused-variable"));
				argv.push_back(const_cast<char *>("-Wno-uninitialized"));
				argv.push_back(const_cast<char *>("-Wno-unused-function"));
				argv.push_back(const_cast<char *>(std_arg.get_data()));
				if (j->spec.position_invariant) {
					argv.push_back(const_cast<char *>("-fpreserve-invariance"));
				}
				argv.push_back(const_cast<char *>(math_arg.get_data()));
				argv.push_back(const_cast<char *>(src_arg.get_data()));
				argv.push_back(const_cast<char *>("-o"));
				argv.push_back(const_cast<char *>(out_arg.get_data()));
				argv.push_back(nullptr);

				posix_spawn_file_actions_t actions;
				posix_spawn_file_actions_init(&actions);
				posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
				posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

				posix_spawnattr_t attr;
				posix_spawnattr_init(&attr);
				posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
				posix_spawnattr_setpgroup(&attr, 0);

				pid_t child_pid = -1;
				const int spawn_rc = ::posix_spawn(&child_pid, "/usr/bin/xcrun", &actions, &attr, argv.ptr(), environ);
				posix_spawnattr_destroy(&attr);
				posix_spawn_file_actions_destroy(&actions);

				if (spawn_rc == 0 && child_pid > 0) {
					int status = 0;
					bool exited = false;
					for (uint32_t poll_i = 0; poll_i < 750u; ++poll_i) {
						const pid_t w = ::waitpid(child_pid, &status, WNOHANG);
						if (w == child_pid) {
							exited = true;
							break;
						}
						if (w < 0) {
							break;
						}
						if (j->tearing_down->load(std::memory_order_acquire)) {
							::kill(-child_pid, SIGKILL);
							::waitpid(child_pid, &status, 0);
							break;
						}
						::usleep(20000);
					}
					if (!exited && !j->tearing_down->load(std::memory_order_acquire)) {
						::kill(-child_pid, SIGKILL);
						::waitpid(child_pid, &status, 0);
					}
					if (exited && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
							!j->tearing_down->load(std::memory_order_acquire) &&
							FileAccess::exists(tmp_out) && FileAccess::get_size(tmp_out) > 0) {
						DirAccess::rename_absolute(tmp_out, j->spec.path);
					}
				}
			}
			if (FileAccess::exists(tmp_src)) {
				DirAccess::remove_absolute(tmp_src);
			}
			if (FileAccess::exists(tmp_out)) {
				DirAccess::remove_absolute(tmp_out);
			}
		}
	}
	dispatch_semaphore_signal(air_compile_sem);
	cleanup_and_exit();
}
} // namespace

void RenderingDeviceDriverMetal::_maybe_enqueue_render_air_cache_compile(const std::shared_ptr<MDLibrary> &p_library) {
	if (!render_air_cache_enabled ||
			pipeline_cache_mode != PipelineCacheMode::PERSIST ||
			archive_tearing_down.load(std::memory_order_acquire) ||
			_air_compile_group == nullptr ||
			!p_library ||
			!p_library->is_lazy_library() ||
			p_library->was_loaded_from_air_cache() ||
			!_has_xcrun_metal_toolchain()) {
		return;
	}
	const MDLibrary::AirCacheSpec *spec = p_library->get_air_cache_spec();
	if (spec == nullptr || spec->path.is_empty()) {
		return;
	}
	if (FileAccess::exists(spec->path)) {
		return;
	}
	if (!p_library->try_claim_air_compile()) {
		return;
	}
	{
		MutexLock lock(air_compile_mutex);
		if (air_compile_dispatched.has(spec->path)) {
			return;
		}
		air_compile_dispatched.insert(spec->path);
	}

	auto *job = new RenderAirCompileJob{
		this,
		p_library,
		Vector<uint8_t>(),
		*spec,
		RENDER_AIR_CACHE_MAX_DIR_BYTES,
		&archive_tearing_down,
		_air_compile_group,
	};
	dispatch_group_enter(_air_compile_group);
	dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
	dispatch_async_f(q, job, &_run_air_compile_job);
}
#endif

struct MetalArchiveReleaseJob {
	RenderingDeviceDriverMetal *driver = nullptr;
	NS::SharedPtr<MTL::BinaryArchive> archive;
	String cache_path;
	uint32_t archive_count = 0;
	uint64_t compute_idle_epoch = 0;
	bool serialize = false;
	bool release_archive = false;
};

#ifdef __APPLE__
// V53-R21: Keep Metal compiler temporaries draining through the local
// NS::AutoreleasePool without firing mid-startup malloc_zone_pressure_relief
// (which creates a -590 MB MADV_FREE_REUSABLE sawtooth across post_startup).
// On iOS, record cold PSO completions so begin_segment() can issue a single
// debounced post-warmup relief once the initial compilation burst settles.
struct AppleColdPsoReliefGuard {
#if defined(IOS_ENABLED)
	RenderingDeviceDriverMetal *driver = nullptr;
#endif
	bool compiled_cold = false;
	explicit AppleColdPsoReliefGuard(RenderingDeviceDriverMetal *p_driver) {
#if defined(IOS_ENABLED)
		driver = p_driver;
#else
		(void)p_driver;
#endif
	}
	~AppleColdPsoReliefGuard() {
#if defined(IOS_ENABLED)
		if (compiled_cold && driver != nullptr) {
			driver->_ios_record_cold_pso_compile();
		}
#else
		(void)compiled_cold;
#endif
	}
};
#endif

#if defined(IOS_ENABLED)
static std::atomic<bool> s_ios_relief_inflight{ false };

static uint64_t _ios_query_phys_footprint_bytes() {
	task_vm_info_data_t vm_info = {};
	mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
	if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info), &count) == KERN_SUCCESS) {
		return static_cast<uint64_t>(vm_info.phys_footprint);
	}
	return 0ull;
}

static void _ios_async_malloc_relief_cb(void *) {
	malloc_zone_pressure_relief(nullptr, 0);
	s_ios_relief_inflight.store(false, std::memory_order_release);
}

void RenderingDeviceDriverMetal::_ios_record_cold_pso_compile() {
	ios_cold_pso_burst_count.fetch_add(1u, std::memory_order_relaxed);
	ios_cold_pso_last_frame.store(last_segment_frame.load(std::memory_order_relaxed), std::memory_order_release);
}

void RenderingDeviceDriverMetal::_ios_maybe_relief_after_archive_release(bool p_is_compute) {
	if (archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	std::atomic<bool> &flag = p_is_compute ? ios_compute_archive_relief_done : ios_render_archive_relief_done;
	if (!flag.exchange(true, std::memory_order_acq_rel)) {
		const uint32_t burst_count = ios_cold_pso_burst_count.load(std::memory_order_acquire);
		// One-shot reclaim on the archive-release worker once warmup archives drop,
		// so transient libMTLCompiler / MTLBinaryArchive slabs don't stay pinned on iOS.
		// begin_segment() remains 100% free of synchronous malloc_zone_pressure_relief calls.
		(void)_sweep_warm_lazy_libraries(last_segment_frame.load(std::memory_order_acquire), /*p_force_all=*/false);
		if (tight_4gb_ios || _ios_query_phys_footprint_bytes() > IOS_ARCHIVE_RELEASE_RELIEF_RSS_BYTES_HIGH_MEM) {
			malloc_zone_pressure_relief(nullptr, 0);
		}
		ios_last_relief_cold_count.store(burst_count, std::memory_order_release);
	}
}

void RenderingDeviceDriverMetal::_ios_maybe_relief_after_cold_pso_burst(uint32_t p_current_frame) {
	if (archive_tearing_down.load(std::memory_order_acquire) ||
			s_ios_relief_inflight.load(std::memory_order_acquire)) {
		return;
	}
	const uint32_t burst_count = ios_cold_pso_burst_count.load(std::memory_order_acquire);
	if (burst_count == 0u || burst_count <= ios_last_relief_cold_count.load(std::memory_order_acquire)) {
		return;
	}
	// While warmup archives are active or their background release task is still
	// pending, defer so archive release can reclaim both archive and compiler pages.
	if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP &&
			(archive_active.load(std::memory_order_acquire) ||
					compute_archive_active.load(std::memory_order_acquire) ||
					(archive_released_after_warmup.load(std::memory_order_acquire) &&
							!ios_render_archive_relief_done.load(std::memory_order_acquire)) ||
					(compute_archive_released_after_warmup.load(std::memory_order_acquire) &&
							!ios_compute_archive_relief_done.load(std::memory_order_acquire)))) {
		return;
	}
	const uint32_t last_frame = ios_cold_pso_last_frame.load(std::memory_order_acquire);
	if (p_current_frame < ARCHIVE_WARMUP_MIN_FRAMES ||
			p_current_frame < last_frame ||
			(p_current_frame - last_frame) < IOS_COLD_PSO_RELIEF_IDLE_FRAMES) {
		return;
	}
	// Never call malloc_zone_pressure_relief() synchronously on the Render Thread
	// inside begin_segment(). Only dispatch asynchronous utility-queue relief on
	// iOS if phys_footprint exceeds the device-tier threshold.
	ios_last_relief_cold_count.store(burst_count, std::memory_order_release);
	const uint64_t emergency_threshold = tight_4gb_ios
			? IOS_EMERGENCY_RELIEF_RSS_BYTES
			: IOS_EMERGENCY_RELIEF_RSS_BYTES_HIGH_MEM;
	if (_ios_query_phys_footprint_bytes() <= emergency_threshold) {
		return;
	}
	if (!s_ios_relief_inflight.exchange(true, std::memory_order_acq_rel)) {
		ios_post_warmup_relief_done.store(true, std::memory_order_relaxed);
		dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), nullptr, &_ios_async_malloc_relief_cb);
	}
}
#endif

namespace {

struct LocalDriverRegistry {
	Mutex mutex;
	LocalVector<RenderingDeviceDriverMetal *> drivers;
	std::atomic<uint32_t> count{ 0 };
};

LocalDriverRegistry &get_local_driver_registry() {
	static LocalDriverRegistry registry;
	return registry;
}

Mutex &get_global_archive_disk_flush_mutex() {
	static Mutex mutex;
	return mutex;
}

String metal_archive_layer_path(const String &p_base_path, uint32_t p_layer_index) {
	if (p_layer_index == 0u) {
		return p_base_path;
	}
	if (p_layer_index == 1u) {
		return p_base_path + ".delta";
	}
	return p_base_path + ".delta" + String::num_uint64(p_layer_index);
}

} // namespace

NS::SharedPtr<MTL::BinaryArchive> RenderingDeviceDriverMetal::_load_archive_layer(const String &p_user_path, const String &p_aot_dir, bool p_use_user_cache, uint64_t p_max_bytes, uint64_t *r_loaded_bytes) {
	// Shipped layers use the same device/build fingerprint as user layers. Never
	// copy them into a writable cache or purge them on an oversized entry.
	const String shipped_path = p_aot_dir.is_empty() ? String() : p_aot_dir.path_join("metal").path_join(p_user_path.get_file());
	const bool shipped = !shipped_path.is_empty() && FileAccess::exists(shipped_path);
	const String gen1_path = p_user_path + ".gen1";
	const bool use_user_primary = !shipped && p_use_user_cache && FileAccess::exists(p_user_path);
	const bool use_user_gen1 = !shipped && !use_user_primary && p_use_user_cache && FileAccess::exists(gen1_path);
	if (!shipped && !use_user_primary && !use_user_gen1) {
		return nullptr;
	}
	const String &path = shipped ? shipped_path : (use_user_primary ? p_user_path : gen1_path);
	const int64_t size = FileAccess::get_size(path);
	if (size >= 0 && static_cast<uint64_t>(size) > p_max_bytes) {
		if (shipped) {
			WARN_PRINT(vformat("Oversized shipped Metal binary archive '%s' (%s bytes).", path, size));
			return nullptr;
		}
		WARN_PRINT(vformat("Purging oversized Metal binary archive '%s' (%s bytes).", path, size));
		MutexLock global_disk_lock(get_global_archive_disk_flush_mutex());
		MutexLock disk_flush_lock(archive_disk_flush_mutex);
		DirAccess::remove_absolute(path);
		const String instance_tmp_path = _make_archive_temp_path(path);
		if (FileAccess::exists(instance_tmp_path)) {
			DirAccess::remove_absolute(instance_tmp_path);
		}
		const String legacy_tmp_path = path + ".tmp";
		if (FileAccess::exists(legacy_tmp_path)) {
			DirAccess::remove_absolute(legacy_tmp_path);
		}
		return nullptr;
	}
	NS::SharedPtr<MTL::BinaryArchiveDescriptor> desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
	desc->setUrl(NS::URL::fileURLWithPath(conv::to_nsstring(path)));
	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::BinaryArchive> layer = NS::TransferPtr(device->newBinaryArchive(desc.get(), &error));
	if (error || !layer) {
		if (shipped) {
			WARN_PRINT(vformat("Metal could not load shipped binary archive '%s'.", path));
		} else {
			WARN_PRINT(vformat("Metal could not load user binary archive '%s'; removing corrupt cache file.", path));
			MutexLock global_disk_lock(get_global_archive_disk_flush_mutex());
			MutexLock disk_flush_lock(archive_disk_flush_mutex);
			DirAccess::remove_absolute(path);
		}
		return nullptr;
	}
	if (r_loaded_bytes != nullptr && size > 0) {
		*r_loaded_bytes += static_cast<uint64_t>(size);
	}
	return layer;
}

NS::SharedPtr<MTL::BinaryArchive> RenderingDeviceDriverMetal::_acquire_pipeline_archive() {
	if (pipeline_cache_mode == PipelineCacheMode::DISABLED || archive_tearing_down.load(std::memory_order_acquire) || device == nullptr) {
		return nullptr;
	}
	const bool allow_disk_reopen = (pipeline_cache_mode == PipelineCacheMode::PERSIST) && archive_disk_enabled.load(std::memory_order_acquire);
	const bool render_ram_released = archive_ram_released.load(std::memory_order_acquire);
	const uint32_t render_ram_released_frame = archive_ram_released_frame.load(std::memory_order_relaxed);
	const uint32_t render_cur_frame = last_segment_frame.load(std::memory_order_acquire);
	if (!compute_archive_should_reopen(
				pipeline_cache_mode,
				archive_released_after_warmup.load(std::memory_order_acquire),
				render_ram_released,
				render_ram_released_frame,
				render_cur_frame,
				ARCHIVE_REOPEN_COOLDOWN_FRAMES,
				allow_disk_reopen)) {
		return nullptr;
	}
	{
		MutexLock lock(archive_mutex);
		if (archive) {
			archive_activity_this_frame = true;
			return archive;
		}
	}
	if (!archive_disk_enabled.load(std::memory_order_acquire) ||
			pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) {
		return nullptr;
	}
	// Rolling-window lazy reopen: wait for any in-flight flush/release task so the
	// on-disk archive is fully committed before opening a fresh window.
	_wait_archive_release_task();
	if (archive_tearing_down.load(std::memory_order_acquire) || !archive_disk_enabled.load(std::memory_order_acquire)) {
		return nullptr;
	}
	{
		MutexLock lock(archive_mutex);
		if (archive) {
			archive_activity_this_frame = true;
			return archive;
		}
	}

	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	String cache_path = _pipeline_get_cache_path();
	DirAccess::make_dir_recursive_absolute(cache_path.get_base_dir());

	const String aot_dir = OS::get_singleton()->get_environment("ANGE_AOT_METAL_CACHE_DIR");
	const uint64_t max_bytes = _is_archive_cap_enforced() ? archive_max_bytes : UINT64_MAX;

	bool layer_exists[MAX_READONLY_ARCHIVE_LAYERS] = {};
	uint64_t layer_mtimes[MAX_READONLY_ARCHIVE_LAYERS] = {};
	bool layer_is_shipped[MAX_READONLY_ARCHIVE_LAYERS] = {};
	for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
		const String lp = metal_archive_layer_path(cache_path, li);
		const String shipped_lp = aot_dir.is_empty() ? String() : aot_dir.path_join("metal").path_join(lp.get_file());
		if (!shipped_lp.is_empty() && FileAccess::exists(shipped_lp)) {
			layer_exists[li] = true;
			layer_is_shipped[li] = true;
			layer_mtimes[li] = UINT64_MAX;
		} else if (FileAccess::exists(lp)) {
			layer_exists[li] = true;
			layer_mtimes[li] = FileAccess::get_modified_time(lp);
		} else if (FileAccess::exists(lp + ".gen1")) {
			layer_exists[li] = true;
			layer_mtimes[li] = FileAccess::get_modified_time(lp + ".gen1");
		}
	}
	bool layer_overflow = false;
	const uint32_t write_idx = select_archive_write_layer_index(layer_exists, layer_mtimes, layer_is_shipped, MAX_READONLY_ARCHIVE_LAYERS, layer_overflow);
	if (layer_overflow) {
		archive_layer_overflows.fetch_add(1u, std::memory_order_relaxed);
		if (write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
			print_verbose(vformat("Metal render binary archive layers full (%d); rotating oldest delta slot %d for writes.", int(MAX_READONLY_ARCHIVE_LAYERS), int(write_idx)));
		} else {
			print_verbose(vformat("Metal render binary archive layers (%d) are all shipped AOT; mounting all read-only and skipping delta writes.", int(MAX_READONLY_ARCHIVE_LAYERS)));
		}
	}
	NS::SharedPtr<MTL::BinaryArchive> loaded_layers[MAX_READONLY_ARCHIVE_LAYERS];
	uint32_t loaded_layer_count = 0;
	uint64_t total_loaded_bytes = 0;
	for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
		// Never mount a chosen writable user slot read-only; replacing it while open would race Metal readers.
		if (!layer_is_shipped[li] && li == write_idx) {
			continue;
		}
		NS::SharedPtr<MTL::BinaryArchive> layer = _load_archive_layer(metal_archive_layer_path(cache_path, li), aot_dir, true, max_bytes, &total_loaded_bytes);
		if (layer) {
			loaded_layers[loaded_layer_count++] = std::move(layer);
		}
	}
	if (total_loaded_bytes > 0) {
		render_archive_loaded_disk_bytes.store(total_loaded_bytes, std::memory_order_relaxed);
	}
	const bool loaded_from_disk = (loaded_layer_count > 0u);

	NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::BinaryArchive> loaded_archive = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &error));
	if (!loaded_archive) {
		return nullptr;
	}

	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		if (archive_tearing_down.load(std::memory_order_acquire) || !archive_disk_enabled.load(std::memory_order_acquire)) {
			return nullptr;
		}
		if (archive) {
			archive_activity_this_frame = true;
			return archive;
		}
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			archive_readonly_layers[li] = (li < loaded_layer_count) ? std::move(loaded_layers[li]) : nullptr;
		}
		archive_readonly_count = loaded_layer_count;
		archive_write_layer_index = write_idx;
		archive = loaded_archive;
		dropped_entries = std::move(archive_recorded_entries);
		archive_recorded_entries.clear();
		archive_recorded_owner = archive.get();
		archive_committed_entry_count = 0;
		archive_committed_path = String();
		archive_recorded_overflowed = false;
		archive_count = 1;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = loaded_from_disk;
		archive_activity_this_frame = true;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		archive_ram_released.store(false, std::memory_order_release);
		archive_active.store(true, std::memory_order_release);
	}
	dropped_entries.clear();
	return loaded_archive;
}

bool RenderingDeviceDriverMetal::_can_add_to_pipeline_archive(MTL::BinaryArchive *p_archive, bool p_is_compute, uint64_t p_pipeline_key_hash, bool p_check_unarchivable) {
	MutexLock lock(archive_mutex);
	if (archive.get() != p_archive) {
		return false;
	}
	if (!p_is_compute && p_check_unarchivable && unarchivable_render_pipeline_keys.has(p_pipeline_key_hash)) {
		return false;
	}
	if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) {
		if (archive_added_pipelines >= ARCHIVE_WARMUP_MAX_PIPELINES) {
			return false;
		}
		if (p_is_compute && archive_added_compute_pipelines >= ARCHIVE_WARMUP_MAX_COMPUTE_PIPELINES) {
			return false;
		}
	}
	return true;
}

void RenderingDeviceDriverMetal::_record_pipeline_archive_addition(MTL::BinaryArchive *p_archive, bool p_is_compute, uint64_t p_pipeline_key_hash, NS::SharedPtr<MTL::RenderPipelineDescriptor> p_desc, const CharString &p_shader_name) {
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		if (archive.get() == p_archive) {
			archive_count += 1;
			archive_added_pipelines += 1;
			if (p_is_compute) {
				archive_added_compute_pipelines += 1;
			}
			archive_dirty = true;
			archive_dirty_flag.store(true, std::memory_order_release);
			if (!p_is_compute && p_desc) {
				if (archive_recorded_owner != p_archive) {
					dropped_entries = std::move(archive_recorded_entries);
					archive_recorded_entries.clear();
					archive_recorded_owner = p_archive;
					archive_committed_entry_count = 0;
					archive_committed_path = String();
					archive_recorded_overflowed = false;
				}
				bool duplicate = false;
				for (uint32_t i = 0; i < archive_recorded_entries.size(); ++i) {
					if (archive_recorded_entries[i].pipeline_key_hash == p_pipeline_key_hash) {
						duplicate = true;
						break;
					}
				}
				if (!duplicate) {
					if (archive_recorded_entries.size() < MAX_RECORDED_RENDER_ARCHIVE_ENTRIES) {
						RecordedRenderArchiveEntry entry;
						entry.pipeline_key_hash = p_pipeline_key_hash;
						entry.descriptor = std::move(p_desc);
						entry.shader_name = p_shader_name;
						archive_recorded_entries.push_back(std::move(entry));
					} else {
						archive_recorded_overflowed = true;
					}
				}
			}
		}
	}
	if (!dropped_entries.is_empty() || p_desc) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		dropped_entries.clear();
		p_desc.reset();
	}
}

void RenderingDeviceDriverMetal::_clear_recorded_render_archive_entries_for(MTL::BinaryArchive *p_owner) {
	LocalVector<RecordedRenderArchiveEntry> dropped;
	{
		MutexLock lock(archive_mutex);
		if (p_owner == nullptr || (archive_recorded_owner == p_owner && archive.get() != p_owner)) {
			dropped = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			archive_recorded_owner = nullptr;
			archive_committed_entry_count = 0;
			archive_committed_path = String();
			archive_recorded_overflowed = false;
		}
	}
	if (!dropped.is_empty()) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		dropped.clear();
	}
}

void RenderingDeviceDriverMetal::_reset_poisoned_render_archive(MTL::BinaryArchive *p_poisoned) {
	if (device == nullptr || archive_tearing_down.load(std::memory_order_acquire)) {
		_clear_recorded_render_archive_entries_for(p_poisoned);
		return;
	}
	uint32_t current_write_idx = 0;
	{
		MutexLock lock(archive_mutex);
		if (archive.get() != p_poisoned) {
			return;
		}
		current_write_idx = archive_write_layer_index;
	}
	// If the current write layer already has a persisted file on disk from an earlier
	// clean flush in this session, advance to the next delta slot so subsequent flushes
	// of the fresh archive never overwrite the previously committed layer.
	uint32_t next_write_idx = current_write_idx;
	const String base_path = _pipeline_get_cache_path();
	if (next_write_idx + 1u < MAX_READONLY_ARCHIVE_LAYERS &&
			FileAccess::exists(metal_archive_layer_path(base_path, next_write_idx))) {
		++next_write_idx;
	}
	NS::SharedPtr<MTL::BinaryArchive> fresh;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *err = nullptr;
		fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &err));
	}
	NS::SharedPtr<MTL::BinaryArchive> replaced;
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		if (archive_recorded_owner == p_poisoned) {
			dropped_entries = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			archive_recorded_owner = nullptr;
			archive_committed_entry_count = 0;
			archive_committed_path = String();
			archive_recorded_overflowed = false;
		}
		if (archive.get() == p_poisoned) {
			replaced = std::move(archive);
			archive = std::move(fresh);
			archive_recorded_owner = archive.get();
			archive_write_layer_index = next_write_idx;
			archive_count = archive ? 1u : 0u;
			archive_added_pipelines = 0;
			archive_added_compute_pipelines = 0;
			archive_dirty = false;
			archive_dirty_flag.store(false, std::memory_order_release);
			archive_loaded_from_disk = (archive_readonly_count > 0u);
			archive_activity_this_frame = false;
			archive_idle_frames = 0;
			archive_open_frames = 0;
			archive_active.store(static_cast<bool>(archive), std::memory_order_release);
		}
	}
	if (replaced || fresh || !dropped_entries.is_empty()) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		replaced.reset();
		fresh.reset();
		dropped_entries.clear();
	}
}

void RenderingDeviceDriverMetal::_reset_poisoned_compute_archive(MTL::BinaryArchive *p_poisoned) {
	if (device == nullptr || archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	uint32_t current_write_idx = 0;
	{
		MutexLock lock(compute_archive_mutex);
		if (compute_archive.get() != p_poisoned) {
			return;
		}
		current_write_idx = compute_archive_write_layer_index;
	}
	uint32_t next_write_idx = current_write_idx;
	const String base_path = _pipeline_get_compute_cache_path();
	if (next_write_idx + 1u < MAX_READONLY_ARCHIVE_LAYERS &&
			FileAccess::exists(metal_archive_layer_path(base_path, next_write_idx))) {
		++next_write_idx;
	}
	NS::SharedPtr<MTL::BinaryArchive> fresh;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *err = nullptr;
		fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &err));
	}
	NS::SharedPtr<MTL::BinaryArchive> replaced;
	{
		MutexLock lock(compute_archive_mutex);
		if (compute_archive.get() == p_poisoned) {
			replaced = std::move(compute_archive);
			compute_archive = std::move(fresh);
			compute_archive_write_layer_index = next_write_idx;
			compute_archive_known_keys.clear();
			compute_archive_added_pipelines = 0;
			compute_archive_idle_frames = 0;
			compute_archive_open_frames = 0;
			compute_archive_activity_this_frame = false;
			compute_archive_dirty = false;
			compute_archive_loaded_from_disk = (compute_archive_readonly_count > 0u);
			compute_archive_disk_backed = static_cast<bool>(compute_archive) && (compute_archive_write_layer_index < MAX_READONLY_ARCHIVE_LAYERS);
			compute_archive_active.store(static_cast<bool>(compute_archive), std::memory_order_release);
		}
	}
	if (replaced || fresh) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		replaced.reset();
		fresh.reset();
	}
}

static bool _parse_metal_archive_pipeline_index(const String &p_error, int64_t &r_index) {
	const String needle = "pipeline no. ";
	int pos = p_error.find(needle);
	if (pos < 0) {
		return false;
	}
	int cur = pos + needle.length();
	while (cur < p_error.length() && (p_error[cur] == '\'' || p_error[cur] == '"' || p_error[cur] == ' ')) {
		++cur;
	}
	int start = cur;
	while (cur < p_error.length() && p_error[cur] >= '0' && p_error[cur] <= '9') {
		++cur;
	}
	if (cur == start) {
		return false;
	}
	r_index = p_error.substr(start, cur - start).to_int();
	return r_index >= 0;
}

bool RenderingDeviceDriverMetal::_try_self_heal_render_archive(MTL::BinaryArchive *p_archive, const String &p_cache_path, const String &p_tmp_path, const String &p_initial_error, bool p_enforce_cap, String *r_diag_reason) {
	auto set_diag = [&](const String &p_reason) {
		if (r_diag_reason != nullptr) {
			*r_diag_reason = p_reason;
		}
	};

	if (device == nullptr || p_archive == nullptr) {
		set_diag("missing device or archive");
		print_verbose("Metal binary archive self-heal skipped: missing device or archive.");
		return false;
	}

	// Verify probe writeability before moving/clearing archive_recorded_entries so a
	// transient directory/permission error does not discard recorded entries.
	const String probe_tmp_path = p_tmp_path + ".heal";
	{
		Ref<FileAccess> probe_check = FileAccess::open(probe_tmp_path, FileAccess::WRITE);
		if (probe_check.is_null()) {
			set_diag(vformat("cannot write probe file '%s'", probe_tmp_path));
			print_verbose(vformat("Metal binary archive self-heal skipped: cannot write probe file '%s'.", probe_tmp_path));
			return false;
		}
		probe_check.unref();
		DirAccess::remove_absolute(probe_tmp_path);
	}

	LocalVector<RecordedRenderArchiveEntry> recorded;
	uint32_t committed_count = 0;
	String committed_path;
	uint32_t current_write_idx = 0;
	HashSet<uint64_t> already_quarantined;
	bool has_recorded = false;
	bool owner_mismatch = false;
	{
		MutexLock lock(archive_mutex);
		current_write_idx = archive_write_layer_index;
		if (archive_recorded_owner == p_archive && !archive_recorded_entries.is_empty()) {
			recorded = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			committed_count = archive_committed_entry_count;
			committed_path = archive_committed_path;
			archive_recorded_overflowed = false;
			already_quarantined = unarchivable_render_pipeline_keys;
			has_recorded = true;
		} else {
			owner_mismatch = (archive_recorded_owner != p_archive);
		}
	}
	if (!has_recorded) {
		set_diag(owner_mismatch ? "archive_recorded_owner mismatch" : "no recorded render pipeline entries");
		print_verbose("Metal binary archive self-heal skipped: no recorded render pipeline entries for active archive.");
		return false;
	}

	// Never load committed_path via bdesc->setUrl() to mutate and re-serialize: Metal
	// rejects re-serializing mutated disk-backed archives. When a committed layer already
	// exists on disk, salvage recorded entries into a fresh .delta layer and keep
	// committed_path untouched on disk (promoted to read-only layers when advancing).
	const bool preserve_committed_layer = !committed_path.is_empty() && FileAccess::exists(committed_path);
	const uint32_t next_write_idx = (preserve_committed_layer && (current_write_idx + 1u < MAX_READONLY_ARCHIVE_LAYERS))
			? (current_write_idx + 1u)
			: current_write_idx;
	const bool advancing_layer = (next_write_idx != current_write_idx);
	const String target_path = preserve_committed_layer
			? metal_archive_layer_path(_pipeline_get_cache_path(), next_write_idx)
			: p_cache_path;
	const String target_tmp_path = (target_path == p_cache_path)
			? p_tmp_path
			: _make_archive_temp_path(target_path);

	LocalVector<uint32_t> remaining;
	remaining.reserve(recorded.size());
	{
		HashSet<uint64_t> seen_keys;
		for (uint32_t i = 0; i < recorded.size(); ++i) {
			if (recorded[i].descriptor &&
					!already_quarantined.has(recorded[i].pipeline_key_hash) &&
					!seen_keys.has(recorded[i].pipeline_key_hash)) {
				seen_keys.insert(recorded[i].pipeline_key_hash);
				remaining.push_back(i);
			}
		}
	}

	HashSet<uint64_t> newly_quarantined_keys;
	LocalVector<String> quarantined_names;

	auto record_quarantine = [&](uint32_t p_idx) {
		const uint64_t key_hash = recorded[p_idx].pipeline_key_hash;
		if (!newly_quarantined_keys.has(key_hash)) {
			newly_quarantined_keys.insert(key_hash);
			const char *name_cstr = recorded[p_idx].shader_name.get_data();
			String sname = (name_cstr != nullptr && name_cstr[0] != '\0') ? String::utf8(name_cstr) : String("<unnamed>");
			quarantined_names.push_back(sname);
		}
	};

	auto quarantine_from_remaining = [&](uint32_t p_idx) {
		const uint64_t key_hash = recorded[p_idx].pipeline_key_hash;
		record_quarantine(p_idx);
		LocalVector<uint32_t> filtered;
		filtered.reserve(remaining.size());
		for (uint32_t i = 0; i < remaining.size(); ++i) {
			if (recorded[remaining[i]].pipeline_key_hash != key_hash) {
				filtered.push_back(remaining[i]);
			}
		}
		remaining = std::move(filtered);
	};

	auto commit_newly_quarantined_keys = [&]() {
		if (newly_quarantined_keys.is_empty()) {
			return;
		}
		MutexLock lock(archive_mutex);
		for (const uint64_t &kh : newly_quarantined_keys) {
			if (unarchivable_render_pipeline_keys.size() < MAX_UNARCHIVABLE_RENDER_PIPELINE_KEYS) {
				unarchivable_render_pipeline_keys.insert(kh);
			}
		}
	};

	// Always build from a fresh empty MTL::BinaryArchive (never bdesc->setUrl()).
	auto build_and_serialize = [&](const LocalVector<uint32_t> &p_indices, const String &p_out_path, NS::SharedPtr<MTL::BinaryArchive> *r_archive, String *r_err, LocalVector<uint32_t> *r_add_failed) -> bool {
		NS::SharedPtr<NS::AutoreleasePool> step_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> bdesc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *create_err = nullptr;
		NS::SharedPtr<MTL::BinaryArchive> candidate = NS::TransferPtr(device->newBinaryArchive(bdesc.get(), &create_err));
		if (!candidate || create_err != nullptr) {
			if (r_err != nullptr) {
				if (create_err != nullptr && create_err->localizedDescription() != nullptr && create_err->localizedDescription()->utf8String() != nullptr) {
					*r_err = String("newBinaryArchive failed: ") + String::utf8(create_err->localizedDescription()->utf8String());
				} else {
					*r_err = String("newBinaryArchive returned null");
				}
			}
			return false;
		}
		HashSet<uint64_t> seen_keys;
		for (uint32_t k = 0; k < p_indices.size(); ++k) {
			const uint32_t idx = p_indices[k];
			const RecordedRenderArchiveEntry &entry = recorded[idx];
			if (!entry.descriptor) {
				continue;
			}
			if (seen_keys.has(entry.pipeline_key_hash)) {
				continue;
			}
			seen_keys.insert(entry.pipeline_key_hash);
			NS::Error *add_err = nullptr;
			if (!candidate->addRenderPipelineFunctions(entry.descriptor.get(), &add_err)) {
				if (r_add_failed != nullptr) {
					r_add_failed->push_back(idx);
				}
			}
		}
		if (FileAccess::exists(p_out_path)) {
			DirAccess::remove_absolute(p_out_path);
		}
		DirAccess::make_dir_recursive_absolute(p_out_path.get_base_dir());
		CharString out_utf8 = p_out_path.utf8();
		NS::URL *out_url = NS::URL::fileURLWithPath(NS::String::string(out_utf8.get_data(), NS::UTF8StringEncoding));
		NS::Error *ser_err = nullptr;
		const bool ok = candidate->serializeToURL(out_url, &ser_err);
		if (ok) {
			if (r_archive != nullptr) {
				*r_archive = std::move(candidate);
			}
			return true;
		}
		if (r_err != nullptr) {
			if (ser_err != nullptr && ser_err->localizedDescription() != nullptr && ser_err->localizedDescription()->utf8String() != nullptr) {
				*r_err = String::utf8(ser_err->localizedDescription()->utf8String());
			} else {
				*r_err = String();
			}
		}
		if (FileAccess::exists(p_out_path)) {
			DirAccess::remove_absolute(p_out_path);
		}
		return false;
	};

	auto probe_single = [&](uint32_t p_idx) -> bool {
		LocalVector<uint32_t> one;
		one.push_back(p_idx);
		LocalVector<uint32_t> add_failed;
		const bool ok = build_and_serialize(one, probe_tmp_path, nullptr, nullptr, &add_failed);
		if (FileAccess::exists(probe_tmp_path)) {
			DirAccess::remove_absolute(probe_tmp_path);
		}
		return !ok || !add_failed.is_empty();
	};

	static constexpr uint32_t MAX_QUARANTINE_PROBES = 128;
	static constexpr uint32_t MAX_QUARANTINED_PER_FLUSH = 64;
	uint32_t probes = 0;
	String cur_error = p_initial_error;
	uint32_t error_base_offset = committed_count;
	NS::SharedPtr<MTL::BinaryArchive> clean_archive;
	LocalVector<uint32_t> clean_indices;
	bool healed_with_file = false;
	bool healed_empty_delta = false;

	auto create_empty_delta_archive = [&]() -> bool {
		NS::SharedPtr<NS::AutoreleasePool> step_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> bdesc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *create_err = nullptr;
		clean_archive = NS::TransferPtr(device->newBinaryArchive(bdesc.get(), &create_err));
		if (!clean_archive || create_err != nullptr) {
			clean_archive.reset();
			return false;
		}
		healed_empty_delta = true;
		return true;
	};

	auto try_finish_indices = [&](const LocalVector<uint32_t> &p_indices, bool p_allow_empty, bool p_filter_remaining) -> bool {
		if (p_indices.is_empty()) {
			return p_allow_empty && create_empty_delta_archive();
		}
		LocalVector<uint32_t> add_failed;
		String next_err;
		++probes;
		if (build_and_serialize(p_indices, target_tmp_path, &clean_archive, &next_err, &add_failed)) {
			for (uint32_t fi = 0; fi < add_failed.size(); ++fi) {
				if (p_filter_remaining) {
					quarantine_from_remaining(add_failed[fi]);
				} else {
					record_quarantine(add_failed[fi]);
				}
			}
			if (&clean_indices != &p_indices) {
				clean_indices.clear();
				clean_indices.reserve(p_indices.size());
				for (uint32_t ci = 0; ci < p_indices.size(); ++ci) {
					clean_indices.push_back(p_indices[ci]);
				}
			}
			if (FileAccess::exists(target_tmp_path)) {
				healed_with_file = true;
			} else {
				clean_indices.clear();
				healed_empty_delta = true;
			}
			return true;
		}
		for (uint32_t fi = 0; fi < add_failed.size(); ++fi) {
			if (p_filter_remaining) {
				quarantine_from_remaining(add_failed[fi]);
			} else {
				record_quarantine(add_failed[fi]);
			}
		}
		cur_error = next_err;
		error_base_offset = 0;
		return false;
	};

	// 0. If already-quarantined keys excluded entries or we are switching off a previously
	// committed layer onto a fresh empty delta base, test remaining directly.
	bool healed = ((remaining.size() < recorded.size()) || preserve_committed_layer) && try_finish_indices(remaining, true, true);

	// 1. Fast path for 1 bad pipeline: parse `pipeline no. 'N'` and confirm with a single probe.
	if (!healed && !remaining.is_empty() && probes < MAX_QUARANTINE_PROBES && newly_quarantined_keys.size() < MAX_QUARANTINED_PER_FLUSH) {
		int64_t parsed_no = -1;
		if (_parse_metal_archive_pipeline_index(cur_error, parsed_no)) {
			const bool hint_uses_original_order = (remaining.size() == recorded.size());
			const int64_t rel_candidates[2] = {
				parsed_no - int64_t(error_base_offset),
				parsed_no - int64_t(error_base_offset) - 1,
			};
			bool found_hint = false;
			for (int ci = 0; ci < 2 && !found_hint && probes < MAX_QUARANTINE_PROBES; ++ci) {
				const int64_t rel = rel_candidates[ci];
				uint32_t candidate_rec_idx = UINT32_MAX;
				if (hint_uses_original_order) {
					if (rel >= 0 && uint64_t(rel) < recorded.size()) {
						for (uint32_t ri = 0; ri < remaining.size(); ++ri) {
							if (remaining[ri] == uint32_t(rel)) {
								candidate_rec_idx = uint32_t(rel);
								break;
							}
						}
					}
				} else {
					if (rel >= 0 && uint64_t(rel) < remaining.size()) {
						candidate_rec_idx = remaining[uint32_t(rel)];
					}
				}
				if (candidate_rec_idx != UINT32_MAX) {
					++probes;
					if (probe_single(candidate_rec_idx)) {
						quarantine_from_remaining(candidate_rec_idx);
						found_hint = true;
					}
				}
			}
			if (found_hint) {
				healed = try_finish_indices(remaining, true, true);
			}
		}
	}

	// 2. Worklist divide-and-conquer batch pruner for any remaining failures.
	if (!healed) {
		if (remaining.is_empty()) {
			create_empty_delta_archive();
		} else {
			struct Range {
				uint32_t l = 0;
				uint32_t r = 0;
			};
			clean_indices.clear();
			clean_indices.reserve(remaining.size());
			LocalVector<Range> worklist;
			worklist.push_back(Range{ 0u, remaining.size() });

			while (!worklist.is_empty() &&
					probes < MAX_QUARANTINE_PROBES &&
					newly_quarantined_keys.size() < MAX_QUARANTINED_PER_FLUSH) {
				const Range range = worklist[worklist.size() - 1u];
				worklist.resize(worklist.size() - 1u);
				if (range.l >= range.r) {
					continue;
				}
				LocalVector<uint32_t> slice;
				slice.reserve(range.r - range.l);
				for (uint32_t k = range.l; k < range.r; ++k) {
					const uint32_t rec_idx = remaining[k];
					if (!newly_quarantined_keys.has(recorded[rec_idx].pipeline_key_hash)) {
						slice.push_back(rec_idx);
					}
				}
				if (slice.is_empty()) {
					continue;
				}
				LocalVector<uint32_t> slice_add_failed;
				String slice_err;
				++probes;
				const bool range_ok = build_and_serialize(slice, probe_tmp_path, nullptr, &slice_err, &slice_add_failed);
				if (FileAccess::exists(probe_tmp_path)) {
					DirAccess::remove_absolute(probe_tmp_path);
				}
				for (uint32_t fi = 0; fi < slice_add_failed.size(); ++fi) {
					record_quarantine(slice_add_failed[fi]);
				}
				if (range_ok) {
					for (uint32_t si = 0; si < slice.size(); ++si) {
						const uint32_t rec_idx = slice[si];
						if (!newly_quarantined_keys.has(recorded[rec_idx].pipeline_key_hash)) {
							clean_indices.push_back(rec_idx);
						}
					}
				} else {
					if (!slice_err.is_empty()) {
						cur_error = slice_err;
						error_base_offset = 0;
					}
					if (slice.size() == 1u) {
						record_quarantine(slice[0]);
					} else {
						const uint32_t mid = range.l + (range.r - range.l) / 2u;
						worklist.push_back(Range{ mid, range.r });
						worklist.push_back(Range{ range.l, mid });
					}
				}
			}

			// Always salvage discovered clean_indices via one final build_and_serialize,
			// or commit an empty delta if the entire worklist resolved to quarantined entries.
			if (!clean_indices.is_empty()) {
				LocalVector<uint32_t> salvaged;
				salvaged.reserve(clean_indices.size());
				for (uint32_t idx : clean_indices) {
					salvaged.push_back(idx);
				}
				try_finish_indices(salvaged, false, false);
			} else if (worklist.is_empty()) {
				create_empty_delta_archive();
			}
		}
	}

	if (FileAccess::exists(probe_tmp_path)) {
		DirAccess::remove_absolute(probe_tmp_path);
	}

	// Always commit discovered unarchivable keys so quarantined pipelines never re-enter on subsequent runs.
	commit_newly_quarantined_keys();

	if (!healed_with_file && !healed_empty_delta) {
		if (FileAccess::exists(target_tmp_path)) {
			DirAccess::remove_absolute(target_tmp_path);
		}
		if (target_tmp_path != p_tmp_path && FileAccess::exists(p_tmp_path)) {
			DirAccess::remove_absolute(p_tmp_path);
		}
		clean_archive.reset();
		const String diag = vformat("failed after %d probe(s) (recorded=%d, quarantined=%d, clean=%d, err='%s')",
				probes, recorded.size(), newly_quarantined_keys.size(), clean_indices.size(), cur_error);
		set_diag(diag);
		print_verbose(String("Metal binary archive self-heal ") + diag);
		return false;
	}

	String names_joined;
	for (uint32_t ni = 0; ni < quarantined_names.size(); ++ni) {
		if (ni > 0) {
			names_joined += ", ";
		}
		names_joined += quarantined_names[ni];
	}

	uint32_t surviving_count = 0;
	{
		HashSet<uint64_t> unique_surviving;
		for (uint32_t i = 0; i < clean_indices.size(); ++i) {
			const uint64_t kh = recorded[clean_indices[i]].pipeline_key_hash;
			if (!newly_quarantined_keys.has(kh)) {
				unique_surviving.insert(kh);
			}
		}
		surviving_count = unique_surviving.size();
	}

	if (healed_with_file) {
		if (!FileAccess::exists(target_tmp_path)) {
			clean_archive.reset();
			set_diag(vformat("serialized temp file '%s' missing", target_tmp_path));
			print_verbose(vformat("Metal binary archive self-heal failed: serialized temp file '%s' missing.", target_tmp_path));
			return false;
		}
		if (p_enforce_cap) {
			const int64_t serialized_size = FileAccess::get_size(target_tmp_path);
			if (serialized_size >= 0 && static_cast<uint64_t>(serialized_size) > archive_max_bytes) {
				print_verbose(vformat("Metal binary archive self-healed (quarantined %d: [%s]) and hit cap ('%s' %.1f MiB > %s bytes); purging and starting fresh archive.",
						quarantined_names.size(), names_joined, target_path, serialized_size / (1024.0 * 1024.0), String::num_uint64(archive_max_bytes)));
				DirAccess::remove_absolute(target_tmp_path);
				_rotate_cache_generation_file(target_path, archive_max_bytes);
				archive_rotations.fetch_add(1u, std::memory_order_relaxed);
				clean_archive.reset();
				_rebuild_fresh_render_archive_after_rotation(p_archive);
				return true;
			}
		}
		DirAccess::make_dir_recursive_absolute(target_path.get_base_dir());
		if (DirAccess::rename_absolute(target_tmp_path, target_path) != OK) {
			DirAccess::remove_absolute(target_tmp_path);
			clean_archive.reset();
			set_diag(vformat("rename failed '%s' -> '%s'", target_tmp_path, target_path));
			print_verbose(vformat("Metal binary archive self-heal failed: could not rename '%s' to '%s'.", target_tmp_path, target_path));
			return false;
		}
	}

	NS::SharedPtr<MTL::BinaryArchive> committed_readonly_layer;
	if (preserve_committed_layer && advancing_layer && !archive_tearing_down.load(std::memory_order_acquire)) {
		NS::SharedPtr<NS::AutoreleasePool> load_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> ro_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		CharString committed_utf8 = committed_path.utf8();
		ro_desc->setUrl(NS::URL::fileURLWithPath(NS::String::string(committed_utf8.get_data(), NS::UTF8StringEncoding)));
		NS::Error *ro_err = nullptr;
		committed_readonly_layer = NS::TransferPtr(device->newBinaryArchive(ro_desc.get(), &ro_err));
		if (ro_err != nullptr) {
			committed_readonly_layer.reset();
		}
	}

	NS::SharedPtr<MTL::BinaryArchive> post_heal_fresh;
	if (healed_with_file && (next_write_idx + 1u < MAX_READONLY_ARCHIVE_LAYERS) && !archive_tearing_down.load(std::memory_order_acquire)) {
		NS::SharedPtr<NS::AutoreleasePool> fresh_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
		NS::Error *fresh_err = nullptr;
		post_heal_fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &fresh_err));
		if (fresh_err != nullptr) {
			post_heal_fresh.reset();
		}
	}

	NS::SharedPtr<MTL::BinaryArchive> replaced;
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		auto push_readonly_layer = [&](NS::SharedPtr<MTL::BinaryArchive> &p_layer) {
			if (!p_layer) {
				return;
			}
			for (uint32_t li = 0; li < archive_readonly_count; ++li) {
				if (archive_readonly_layers[li].get() == p_layer.get()) {
					return;
				}
			}
			if (archive_readonly_count < MAX_READONLY_ARCHIVE_LAYERS) {
				archive_readonly_layers[archive_readonly_count++] = std::move(p_layer);
			}
		};

		if (archive_recorded_owner == p_archive) {
			dropped_entries = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			archive_recorded_overflowed = false;
		}
		if (archive.get() == p_archive && !archive_tearing_down.load(std::memory_order_acquire)) {
			replaced = std::move(archive);
			if (preserve_committed_layer && advancing_layer) {
				push_readonly_layer(committed_readonly_layer);
			}
			if (healed_with_file && post_heal_fresh && (next_write_idx + 1u < MAX_READONLY_ARCHIVE_LAYERS)) {
				push_readonly_layer(clean_archive);
				archive = std::move(post_heal_fresh);
				archive_write_layer_index = next_write_idx + 1u;
				archive_recorded_owner = archive.get();
				archive_committed_entry_count = 0;
				archive_committed_path = String();
				archive_count = archive ? 1u : 0u;
				archive_added_pipelines = 0;
				archive_added_compute_pipelines = 0;
			} else {
				archive = std::move(clean_archive);
				archive_write_layer_index = next_write_idx;
				archive_recorded_owner = archive.get();
				archive_committed_entry_count = healed_with_file ? surviving_count : 0u;
				archive_committed_path = healed_with_file ? target_path : String();
				archive_count = archive ? (1u + archive_committed_entry_count) : 0u;
				archive_added_pipelines = archive_committed_entry_count;
				archive_added_compute_pipelines = 0;
			}
			archive_dirty = false;
			archive_dirty_flag.store(false, std::memory_order_release);
			archive_loaded_from_disk = (archive_readonly_count > 0u);
			archive_idle_frames = 0;
			archive_active.store(static_cast<bool>(archive), std::memory_order_release);
		} else if (archive_recorded_owner == p_archive) {
			archive_recorded_owner = nullptr;
			archive_committed_entry_count = 0;
			archive_committed_path = String();
		}
	}
	{
		NS::SharedPtr<NS::AutoreleasePool> release_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		replaced.reset();
		clean_archive.reset();
		committed_readonly_layer.reset();
		post_heal_fresh.reset();
		dropped_entries.clear();
	}

	print_verbose(vformat("Metal binary archive self-healed: quarantined %d unarchivable render pipeline(s) [%s], preserved %d delta pipeline(s) to '%s'.",
			quarantined_names.size(), names_joined, surviving_count, target_path));
	return true;
}

static bool _is_out_of_space_ns_error(NS::Error *p_error) {
	NS::Error *cur = p_error;
	for (int depth = 0; cur != nullptr && depth < 4; ++depth) {
		const NS::Integer code = cur->code();
		NS::ErrorDomain domain = cur->domain();
		String domain_str;
		if (domain != nullptr && domain->utf8String() != nullptr) {
			domain_str = String::utf8(domain->utf8String());
		}
		if (domain_str == "NSCocoaErrorDomain" && code == 640) { // NSFileWriteOutOfSpaceError
			return true;
		}
		if (domain_str == "NSPOSIXErrorDomain" && code == ENOSPC) {
			return true;
		}
		if (cur->localizedDescription() != nullptr && cur->localizedDescription()->utf8String() != nullptr) {
			String desc_lower = String::utf8(cur->localizedDescription()->utf8String()).to_lower();
			if (desc_lower.contains("no space left on device") || desc_lower.contains("out of space")) {
				return true;
			}
		}
		NS::Dictionary *info = cur->userInfo();
		cur = info != nullptr ? info->object<NS::Error>(NS::UnderlyingErrorKey) : nullptr;
	}
	return false;
}

void RenderingDeviceDriverMetal::_serialize_archive_to_path(MTL::BinaryArchive *p_archive, const String &p_cache_path, uint32_t p_archive_count) {
	if (!p_archive || p_cache_path.is_empty() || archive_disk_write_disabled.load(std::memory_order_acquire)) {
		return;
	}
	const bool enforce_cap = _is_archive_cap_enforced();
	if (enforce_cap && p_archive_count > ARCHIVE_MAX_ENTRIES) {
		MutexLock global_disk_lock(get_global_archive_disk_flush_mutex());
		MutexLock disk_flush_lock(archive_disk_flush_mutex);
		std::unique_lock<std::shared_mutex> serialize_lock(archive_serialize_mutex);
		print_verbose(vformat("Metal binary archive hit entry cap (%d > %d); rotating '%s' and starting fresh archive.",
				p_archive_count, ARCHIVE_MAX_ENTRIES, p_cache_path));
		_rotate_cache_generation_file(p_cache_path, archive_max_bytes);
		archive_rotations.fetch_add(1u, std::memory_order_relaxed);
		_rebuild_fresh_render_archive_after_rotation(p_archive);
		return;
	}
	MutexLock global_disk_lock(get_global_archive_disk_flush_mutex());
	MutexLock disk_flush_lock(archive_disk_flush_mutex);
	std::unique_lock<std::shared_mutex> serialize_lock(archive_serialize_mutex);
	++archive_serialize_calls;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		DirAccess::make_dir_recursive_absolute(p_cache_path.get_base_dir());
		String tmp_path = _make_archive_temp_path(p_cache_path);
		CharString tmp_utf8 = tmp_path.utf8();
		NS::String *ns_tmp = NS::String::string(tmp_utf8.get_data(), NS::UTF8StringEncoding);
		NS::URL *target = NS::URL::fileURLWithPath(ns_tmp);
		NS::Error *error = nullptr;
		if (p_archive->serializeToURL(target, &error)) {
			// Metal may report success without writing an archive.
			if (!FileAccess::exists(tmp_path)) {
				_clear_recorded_render_archive_entries_for(p_archive);
				return;
			}
			if (enforce_cap) {
				const int64_t serialized_size = FileAccess::get_size(tmp_path);
				if (serialized_size >= 0 && static_cast<uint64_t>(serialized_size) > archive_max_bytes) {
					print_verbose(vformat("Metal binary archive ('%s' %.1f MiB > %s bytes cap); purging capped cache and starting fresh active archive.",
							p_cache_path, serialized_size / (1024.0 * 1024.0), String::num_uint64(archive_max_bytes)));
					DirAccess::remove_absolute(tmp_path);
					_rotate_cache_generation_file(p_cache_path, archive_max_bytes);
					archive_rotations.fetch_add(1u, std::memory_order_relaxed);
					_rebuild_fresh_render_archive_after_rotation(p_archive);
					return;
				}
			}
			if (DirAccess::rename_absolute(tmp_path, p_cache_path) == OK) {
				// Preventive multi-flush layer promotion: once a writable archive has been
				// serialized to disk, promote it to read-only layers and open a fresh empty
				// archive targeting the next .delta layer so subsequent flushes never mutate
				// and re-serialize a previously serialized archive.
				bool should_promote = false;
				{
					MutexLock lock(archive_mutex);
					should_promote = (archive.get() == p_archive) &&
							(archive_write_layer_index + 1u < MAX_READONLY_ARCHIVE_LAYERS) &&
							(device != nullptr) &&
							!archive_tearing_down.load(std::memory_order_acquire);
				}
				NS::SharedPtr<MTL::BinaryArchive> fresh;
				if (should_promote) {
					NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
					NS::Error *fresh_err = nullptr;
					fresh = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &fresh_err));
					if (fresh_err != nullptr) {
						fresh.reset();
					}
				}
				NS::SharedPtr<MTL::BinaryArchive> dropped_archive;
				LocalVector<RecordedRenderArchiveEntry> dropped_entries;
				{
					MutexLock lock(archive_mutex);
					if (archive_recorded_owner == p_archive) {
						dropped_entries = std::move(archive_recorded_entries);
						archive_recorded_entries.clear();
						archive_recorded_overflowed = false;
					}
					if (archive.get() == p_archive && fresh &&
							(archive_write_layer_index + 1u < MAX_READONLY_ARCHIVE_LAYERS) &&
							!archive_tearing_down.load(std::memory_order_acquire)) {
						bool already_in_readonly = false;
						for (uint32_t li = 0; li < archive_readonly_count; ++li) {
							if (archive_readonly_layers[li].get() == p_archive) {
								already_in_readonly = true;
								break;
							}
						}
						NS::SharedPtr<MTL::BinaryArchive> promoted = std::move(archive);
						if (!already_in_readonly && archive_readonly_count < MAX_READONLY_ARCHIVE_LAYERS && promoted) {
							archive_readonly_layers[archive_readonly_count++] = std::move(promoted);
						} else {
							dropped_archive = std::move(promoted);
						}
						archive = std::move(fresh);
						archive_write_layer_index += 1u;
						archive_recorded_owner = archive.get();
						archive_committed_entry_count = 0;
						archive_committed_path = String();
						archive_count = 1u;
						archive_added_pipelines = 0;
						archive_added_compute_pipelines = 0;
						archive_dirty = false;
						archive_dirty_flag.store(false, std::memory_order_release);
						archive_loaded_from_disk = (archive_readonly_count > 0u);
						archive_idle_frames = 0;
						archive_active.store(true, std::memory_order_release);
					} else if (archive_recorded_owner == p_archive) {
						if (archive.get() == p_archive) {
							archive_committed_entry_count += dropped_entries.size();
							archive_committed_path = p_cache_path;
						} else {
							archive_recorded_owner = nullptr;
							archive_committed_entry_count = 0;
							archive_committed_path = String();
						}
					}
				}
				dropped_archive.reset();
				fresh.reset();
				dropped_entries.clear();
			} else {
				DirAccess::remove_absolute(tmp_path);
			}
		} else {
			String err_desc;
			if (error != nullptr && error->localizedDescription() != nullptr && error->localizedDescription()->utf8String() != nullptr) {
				err_desc = String::utf8(error->localizedDescription()->utf8String());
			}
			if (FileAccess::exists(tmp_path)) {
				DirAccess::remove_absolute(tmp_path);
			}
			if (_is_out_of_space_ns_error(error)) {
				String msg = String("Metal binary archive serialize aborted due to insufficient disk space (ENOSPC): ") + err_desc;
				if (!archive_serialize_failure_warned.exchange(true, std::memory_order_acq_rel)) {
					WARN_PRINT(msg);
				} else {
					print_verbose(msg);
				}
				return;
			}
			String heal_diag;
			if (!_try_self_heal_render_archive(p_archive, p_cache_path, tmp_path, err_desc, enforce_cap, &heal_diag)) {
				if (!err_desc.is_empty() || !heal_diag.is_empty()) {
					String msg = String("Metal binary archive serialize skipped: ") + err_desc + " (resetting in-memory render archive)";
					if (!heal_diag.is_empty()) {
						msg += " [self-heal: " + heal_diag + "]";
					}
					if (!archive_serialize_failure_warned.exchange(true, std::memory_order_acq_rel)) {
						WARN_PRINT(msg);
					} else {
						print_verbose(msg);
					}
				}
				if (FileAccess::exists(tmp_path)) {
					DirAccess::remove_absolute(tmp_path);
				}
				_reset_poisoned_render_archive(p_archive);
				_clear_recorded_render_archive_entries_for(p_archive);
			}
		}
	}
}

bool RenderingDeviceDriverMetal::_compute_archive_has_active_compiles() const {
	return compute_archive_active_compiles.load(std::memory_order_acquire) != 0 ||
			(_async_prewarm_group && dispatch_group_wait(_async_prewarm_group, DISPATCH_TIME_NOW) != 0);
}

bool RenderingDeviceDriverMetal::_claim_idle_compute_archive_flush(MTL::BinaryArchive *p_archive, uint64_t p_idle_epoch) {
	MutexLock lock(compute_archive_mutex);
	if (archive_tearing_down.load(std::memory_order_acquire) || compute_archive.get() != p_archive ||
			compute_archive_activity_epoch != p_idle_epoch || compute_archive_activity_this_frame ||
			compute_archive_idle_frames < PERSIST_ARCHIVE_FLUSH_IDLE_FRAMES ||
			_compute_archive_has_active_compiles() || !compute_archive_dirty) {
		return false;
	}
	compute_archive_dirty = false;
	compute_archive_idle_frames = 0;
	return true;
}

void RenderingDeviceDriverMetal::_serialize_compute_archive_to_path(MTL::BinaryArchive *p_archive, const String &p_cache_path, uint64_t p_idle_epoch) {
	if (!p_archive || p_cache_path.is_empty() || compute_archive_disk_write_disabled.load(std::memory_order_acquire)) {
		return;
	}
	MutexLock global_disk_lock(get_global_archive_disk_flush_mutex());
	MutexLock disk_flush_lock(archive_disk_flush_mutex);
	std::unique_lock<std::shared_mutex> serialize_lock(compute_archive_serialize_mutex);
	if (p_idle_epoch != 0 && !_claim_idle_compute_archive_flush(p_archive, p_idle_epoch)) {
		return;
	}
	bool published = false;
	DEFER([&]() {
		if (!published && p_idle_epoch != 0) {
			MutexLock lock(compute_archive_mutex);
			if (compute_archive.get() == p_archive) {
				compute_archive_dirty = true;
			}
		}
	});
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		DirAccess::make_dir_recursive_absolute(p_cache_path.get_base_dir());
		String tmp_path = _make_archive_temp_path(p_cache_path);
		CharString tmp_utf8 = tmp_path.utf8();
		NS::String *ns_tmp = NS::String::string(tmp_utf8.get_data(), NS::UTF8StringEncoding);
		NS::URL *target = NS::URL::fileURLWithPath(ns_tmp);
		NS::Error *error = nullptr;
		if (p_archive->serializeToURL(target, &error)) {
			if (!FileAccess::exists(tmp_path)) {
				return;
			}
			const int64_t serialized_size = FileAccess::get_size(tmp_path);
			if (serialized_size >= 0 && static_cast<uint64_t>(serialized_size) > compute_archive_max_disk_bytes) {
				print_verbose(vformat("Metal compute binary archive ('%s' %.1f MiB > %s bytes cap); purging capped cache and starting fresh active archive.",
						p_cache_path, serialized_size / (1024.0 * 1024.0), String::num_uint64(compute_archive_max_disk_bytes)));
				DirAccess::remove_absolute(tmp_path);
				_rotate_cache_generation_file(p_cache_path, compute_archive_max_disk_bytes);
				compute_archive_rotations.fetch_add(1u, std::memory_order_relaxed);
				_rebuild_fresh_compute_archive_after_rotation(p_archive);
				published = true;
				return;
			}
			published = DirAccess::rename_absolute(tmp_path, p_cache_path) == OK;
			if (!published) {
				DirAccess::remove_absolute(tmp_path);
			}
		} else {
			if (FileAccess::exists(tmp_path)) {
				DirAccess::remove_absolute(tmp_path);
			}
			if (_is_out_of_space_ns_error(error)) {
				if (error != nullptr && error->localizedDescription() != nullptr && error->localizedDescription()->utf8String() != nullptr) {
					String msg = String("Metal compute binary archive serialize aborted due to insufficient disk space (ENOSPC): ") + error->localizedDescription()->utf8String();
					if (!compute_archive_serialize_failure_warned.exchange(true, std::memory_order_acq_rel)) {
						WARN_PRINT(msg);
					} else {
						print_verbose(msg);
					}
				}
				published = true;
				return;
			}
			if (error != nullptr) {
				String msg = String("Metal compute binary archive serialize skipped: ") + error->localizedDescription()->utf8String() + " (resetting in-memory compute archive)";
				if (!compute_archive_serialize_failure_warned.exchange(true, std::memory_order_acq_rel)) {
					WARN_PRINT(msg);
				} else {
					print_verbose(msg);
				}
			}
			_reset_poisoned_compute_archive(p_archive);
			published = true;
		}
	}
}

void RenderingDeviceDriverMetal::_flush_compute_archive_task_func(void *p_userdata) {
	MetalArchiveReleaseJob *job = static_cast<MetalArchiveReleaseJob *>(p_userdata);
	RenderingDeviceDriverMetal *driver = job->driver;
	const bool did_serialize = job->serialize && !driver->archive_tearing_down.load(std::memory_order_acquire);
	const bool did_release = job->release_archive;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		if (job->archive) {
			if (did_serialize) {
				driver->_serialize_compute_archive_to_path(job->archive.get(), job->cache_path, job->compute_idle_epoch);
			}
			job->archive.reset();
		}
	}
#if defined(IOS_ENABLED)
	if (did_release) {
		driver->_ios_maybe_relief_after_archive_release(true);
	}
#else
	(void)did_release;
#endif
	memdelete(job);
}

void RenderingDeviceDriverMetal::_wait_compute_archive_flush_task() {
	MutexLock task_lock(archive_task_mutex);
	WorkerThreadPool *wtp = WorkerThreadPool::get_singleton();
	for (uint32_t i = 0; i < pending_compute_archive_flush_tasks.size(); ++i) {
		const WorkerThreadPool::TaskID tid = pending_compute_archive_flush_tasks[i];
		if (tid != WorkerThreadPool::INVALID_TASK_ID && wtp != nullptr) {
			wtp->wait_for_task_completion(tid);
		}
	}
	pending_compute_archive_flush_tasks.clear();
}

void RenderingDeviceDriverMetal::_dispatch_compute_archive_release(NS::SharedPtr<MTL::BinaryArchive> p_archive, bool p_serialize) {
	if (!p_archive) {
		return;
	}
	const bool want_serialize = p_serialize &&
			!archive_tearing_down.load(std::memory_order_acquire) &&
			!compute_archive_disk_write_disabled.load(std::memory_order_acquire);
	uint32_t write_idx = 0;
	{
		MutexLock lock(compute_archive_mutex);
		write_idx = compute_archive_write_layer_index;
	}
	const bool can_serialize = want_serialize && write_idx < MAX_READONLY_ARCHIVE_LAYERS;
	String cache_path = can_serialize
			? metal_archive_layer_path(_pipeline_get_compute_cache_path(), write_idx)
			: String();
	if (WorkerThreadPool *wtp = WorkerThreadPool::get_singleton()) {
		MutexLock task_lock(archive_task_mutex);
		bool has_active_flush = false;
		for (int64_t i = int64_t(pending_compute_archive_flush_tasks.size()) - 1; i >= 0; --i) {
			const WorkerThreadPool::TaskID tid = pending_compute_archive_flush_tasks[i];
			if (tid == WorkerThreadPool::INVALID_TASK_ID || wtp->is_task_completed(tid)) {
				if (tid != WorkerThreadPool::INVALID_TASK_ID) {
					wtp->wait_for_task_completion(tid);
				}
				pending_compute_archive_flush_tasks.remove_at_unordered(i);
			} else {
				has_active_flush = true;
			}
		}
		if (!archive_tearing_down.load(std::memory_order_acquire)) {
			MetalArchiveReleaseJob *job = memnew(MetalArchiveReleaseJob);
			job->driver = this;
			job->archive = std::move(p_archive);
			job->cache_path = cache_path;
			// Never launch overlapping compute archive disk serializations or block the render/main thread mid-run.
			job->serialize = can_serialize && !has_active_flush;
			job->release_archive = true;
			pending_compute_archive_flush_tasks.push_back(
					wtp->add_native_task(&_flush_compute_archive_task_func, job, false, "MetalComputeArchiveRelease"));
			return;
		}
	}
	if (can_serialize && !archive_tearing_down.load(std::memory_order_acquire)) {
		_serialize_compute_archive_to_path(p_archive.get(), cache_path);
	}
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		p_archive.reset();
	}
#if defined(IOS_ENABLED)
	_ios_maybe_relief_after_archive_release(true);
#endif
}

void RenderingDeviceDriverMetal::_release_compute_archive_if_capped() {
	if (pipeline_cache_mode != PipelineCacheMode::RELEASE_AFTER_WARMUP ||
			archive_tearing_down.load(std::memory_order_acquire) ||
			!compute_archive_active.load(std::memory_order_acquire)) {
		return;
	}
	NS::SharedPtr<MTL::BinaryArchive> to_release;
	bool need_serialize = false;
	{
		MutexLock lock(compute_archive_mutex);
		if (!compute_archive || compute_archive_added_pipelines < COMPUTE_ARCHIVE_MAX_PIPELINES) {
			return;
		}
		to_release = std::move(compute_archive);
		need_serialize = compute_archive_disk_backed && compute_archive_dirty;
		compute_archive_known_keys.clear();
		compute_archive_added_pipelines = 0;
		compute_archive_idle_frames = 0;
		compute_archive_open_frames = 0;
		compute_archive_activity_this_frame = false;
		compute_archive_dirty = false;
		compute_archive_loaded_from_disk = false;
		compute_archive_disk_backed = false;
		compute_archive_released_after_warmup.store(true, std::memory_order_release);
		compute_archive_active.store(false, std::memory_order_release);
	}
	if (!to_release) {
		return;
	}
	print_verbose("Metal: releasing compute binary pipeline archive immediately upon hitting warmup cap.");
	_dispatch_compute_archive_release(std::move(to_release), need_serialize);
}

NS::SharedPtr<MTL::BinaryArchive> RenderingDeviceDriverMetal::_ensure_compute_archive(bool p_enable_disk) {
	if (pipeline_cache_mode == PipelineCacheMode::DISABLED || archive_tearing_down.load(std::memory_order_acquire) || device == nullptr) {
		return nullptr;
	}
	const bool compute_ram_released_1 = compute_archive_ram_released.load(std::memory_order_acquire);
	const uint32_t compute_ram_released_frame_1 = compute_archive_ram_released_frame.load(std::memory_order_relaxed);
	const uint32_t cur_frame = last_segment_frame.load(std::memory_order_acquire);
	if (!compute_archive_should_reopen(
				pipeline_cache_mode,
				compute_archive_released_after_warmup.load(std::memory_order_acquire),
				compute_ram_released_1,
				compute_ram_released_frame_1,
				cur_frame,
				ARCHIVE_REOPEN_COOLDOWN_FRAMES,
				p_enable_disk)) {
		return nullptr;
	}
	if (p_enable_disk) {
		compute_archive_disk_enabled.store(true, std::memory_order_release);
	}
	{
		MutexLock lock(compute_archive_mutex);
		const bool compute_ram_released_2 = compute_archive_ram_released.load(std::memory_order_acquire);
		const uint32_t compute_ram_released_frame_2 = compute_archive_ram_released_frame.load(std::memory_order_relaxed);
		if (!compute_archive_should_reopen(
					pipeline_cache_mode,
					compute_archive_released_after_warmup.load(std::memory_order_acquire),
					compute_ram_released_2,
					compute_ram_released_frame_2,
					cur_frame,
					ARCHIVE_REOPEN_COOLDOWN_FRAMES,
					p_enable_disk)) {
			return nullptr;
		}
		if (compute_archive && (!p_enable_disk || compute_archive_disk_backed || compute_archive_write_layer_index >= MAX_READONLY_ARCHIVE_LAYERS)) {
			return compute_archive;
		}
	}

	// Serialize initial disk load across concurrent prewarm/RT threads so the
	// persistent compute_pipelines.*.cache archive is opened once and shared.
	MutexLock init_lock(compute_archive_init_mutex);
	// Wait for any in-flight flush/release task so the on-disk compute archive is
	// fully committed before lazily reopening a new rolling window.
	_wait_compute_archive_flush_task();
	if (archive_tearing_down.load(std::memory_order_acquire)) {
		return nullptr;
	}
	const bool compute_ram_released_3 = compute_archive_ram_released.load(std::memory_order_acquire);
	const uint32_t compute_ram_released_frame_3 = compute_archive_ram_released_frame.load(std::memory_order_relaxed);
	const uint32_t cur_frame_3 = last_segment_frame.load(std::memory_order_acquire);
	if (!compute_archive_should_reopen(
				pipeline_cache_mode,
				compute_archive_released_after_warmup.load(std::memory_order_acquire),
				compute_ram_released_3,
				compute_ram_released_frame_3,
				cur_frame_3,
				ARCHIVE_REOPEN_COOLDOWN_FRAMES,
				p_enable_disk)) {
		return nullptr;
	}
	{
		MutexLock lock(compute_archive_mutex);
		if (compute_archive && (!p_enable_disk || compute_archive_disk_backed || compute_archive_write_layer_index >= MAX_READONLY_ARCHIVE_LAYERS)) {
			return compute_archive;
		}
	}

	const bool use_disk = p_enable_disk || compute_archive_disk_enabled.load(std::memory_order_acquire);

	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	NS::SharedPtr<MTL::BinaryArchive> loaded_layers[MAX_READONLY_ARCHIVE_LAYERS];
	uint32_t loaded_layer_count = 0;
	uint32_t write_idx = 0;
	bool loaded_from_disk = false;
	uint64_t total_loaded_bytes = 0;

	// Local RenderingDevices have no writable pipeline cache, but they consume
	// the same offline compute pipelines as the main device.
	const String aot_dir = OS::get_singleton() ? OS::get_singleton()->get_environment("ANGE_AOT_METAL_CACHE_DIR") : String();
	if ((use_disk && OS::get_singleton()) || !aot_dir.is_empty()) {
		const String cache_path = _pipeline_get_compute_cache_path();
		bool layer_exists[MAX_READONLY_ARCHIVE_LAYERS] = {};
		uint64_t layer_mtimes[MAX_READONLY_ARCHIVE_LAYERS] = {};
		bool layer_is_shipped[MAX_READONLY_ARCHIVE_LAYERS] = {};
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			const String lp = metal_archive_layer_path(cache_path, li);
			const String shipped_lp = aot_dir.is_empty() ? String() : aot_dir.path_join("metal").path_join(lp.get_file());
			if (!shipped_lp.is_empty() && FileAccess::exists(shipped_lp)) {
				layer_exists[li] = true;
				layer_is_shipped[li] = true;
				layer_mtimes[li] = UINT64_MAX;
			} else if (use_disk && FileAccess::exists(lp)) {
				layer_exists[li] = true;
				layer_mtimes[li] = FileAccess::get_modified_time(lp);
			} else if (use_disk && FileAccess::exists(lp + ".gen1")) {
				layer_exists[li] = true;
				layer_mtimes[li] = FileAccess::get_modified_time(lp + ".gen1");
			}
		}
		bool layer_overflow = false;
		write_idx = select_archive_write_layer_index(layer_exists, layer_mtimes, layer_is_shipped, MAX_READONLY_ARCHIVE_LAYERS, layer_overflow);
		if (layer_overflow) {
			compute_archive_layer_overflows.fetch_add(1u, std::memory_order_relaxed);
			if (write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
				print_verbose(vformat("Metal compute binary archive layers full (%d); rotating oldest delta slot %d for writes.", int(MAX_READONLY_ARCHIVE_LAYERS), int(write_idx)));
			} else {
				print_verbose(vformat("Metal compute binary archive layers (%d) are all shipped AOT; mounting all read-only and skipping delta writes.", int(MAX_READONLY_ARCHIVE_LAYERS)));
			}
		}
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			if (use_disk && !layer_is_shipped[li] && li == write_idx) {
				continue;
			}
			NS::SharedPtr<MTL::BinaryArchive> layer = _load_archive_layer(metal_archive_layer_path(cache_path, li), aot_dir, use_disk, compute_archive_max_disk_bytes, &total_loaded_bytes);
			if (layer) {
				loaded_layers[loaded_layer_count++] = std::move(layer);
			}
		}
		if (total_loaded_bytes > 0) {
			compute_archive_loaded_disk_bytes.store(total_loaded_bytes, std::memory_order_relaxed);
		}
		loaded_from_disk = (loaded_layer_count > 0u);
	}
	NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::BinaryArchive> loaded_archive = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &error));
	if (!loaded_archive) {
		return nullptr;
	}

	NS::SharedPtr<MTL::BinaryArchive> replaced;
	NS::SharedPtr<MTL::BinaryArchive> replaced_layers[MAX_READONLY_ARCHIVE_LAYERS];
	{
		MutexLock lock(compute_archive_mutex);
		if (archive_tearing_down.load(std::memory_order_acquire)) {
			return nullptr;
		}
		if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP && !p_enable_disk &&
				compute_archive_released_after_warmup.load(std::memory_order_acquire)) {
			return nullptr;
		}
		if (compute_archive && (!p_enable_disk || compute_archive_disk_backed || compute_archive_write_layer_index >= MAX_READONLY_ARCHIVE_LAYERS)) {
			return compute_archive;
		}
		replaced = std::move(compute_archive);
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			replaced_layers[li] = std::move(compute_archive_readonly_layers[li]);
			compute_archive_readonly_layers[li] = (li < loaded_layer_count) ? std::move(loaded_layers[li]) : nullptr;
		}
		compute_archive_readonly_count = loaded_layer_count;
		compute_archive_write_layer_index = write_idx;
		compute_archive = loaded_archive;
		compute_archive_known_keys.clear();
		compute_archive_added_pipelines = 0;
		compute_archive_idle_frames = 0;
		compute_archive_open_frames = 0;
		compute_archive_activity_this_frame = !p_enable_disk;
		compute_archive_dirty = false;
		compute_archive_loaded_from_disk = loaded_from_disk;
		compute_archive_disk_backed = use_disk && (write_idx < MAX_READONLY_ARCHIVE_LAYERS);
		if (p_enable_disk) {
			compute_archive_ram_released.store(false, std::memory_order_release);
		}
		compute_archive_active.store(true, std::memory_order_release);
	}
	replaced.reset();
	for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
		replaced_layers[li].reset();
	}
	return loaded_archive;
}

void RenderingDeviceDriverMetal::_maybe_flush_compute_archive() {
	if (pipeline_cache_mode == PipelineCacheMode::DISABLED || archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) {
		if (!compute_archive_active.load(std::memory_order_acquire)) {
			return;
		}
		NS::SharedPtr<MTL::BinaryArchive> to_release;
		bool need_serialize = false;
		{
			MutexLock lock(compute_archive_mutex);
			if (!compute_archive) {
				compute_archive_active.store(false, std::memory_order_release);
				return;
			}
			++compute_archive_open_frames;
			if (compute_archive_activity_this_frame) {
				compute_archive_activity_this_frame = false;
				compute_archive_idle_frames = 0;
			} else {
				++compute_archive_idle_frames;
			}
			const bool had_compute_activity = compute_archive_added_pipelines > 0 ||
					total_compute_archive_hits.load(std::memory_order_relaxed) > 0;
			const bool fast_aot_release = tight_4gb_ios && !compute_archive_dirty;
			const uint32_t idle_limit = fast_aot_release ? ARCHIVE_WARMUP_IDLE_FRAMES_4GB_IOS_CLEAN : COMPUTE_ARCHIVE_FLUSH_IDLE_FRAMES;
			const uint32_t max_frames_limit = fast_aot_release ? ARCHIVE_WARMUP_MAX_FRAMES_4GB_IOS_CLEAN : COMPUTE_ARCHIVE_WARMUP_MAX_FRAMES;
			const bool idle_ready = had_compute_activity &&
					compute_archive_idle_frames >= idle_limit;
			const bool ceiling_reached = compute_archive_open_frames >= max_frames_limit;
			const bool pipeline_cap_reached = compute_archive_added_pipelines >= COMPUTE_ARCHIVE_MAX_PIPELINES;
			if (!idle_ready && !ceiling_reached && !pipeline_cap_reached) {
				return;
			}
			to_release = std::move(compute_archive);
			need_serialize = compute_archive_disk_backed && compute_archive_dirty;
			compute_archive_known_keys.clear();
			compute_archive_added_pipelines = 0;
			compute_archive_idle_frames = 0;
			compute_archive_open_frames = 0;
			compute_archive_activity_this_frame = false;
			compute_archive_dirty = false;
			compute_archive_loaded_from_disk = false;
			compute_archive_disk_backed = false;
			compute_archive_released_after_warmup.store(true, std::memory_order_release);
			compute_archive_active.store(false, std::memory_order_release);
		}
		if (!to_release) {
			return;
		}
		print_verbose("Metal: releasing compute binary pipeline archive after warmup to reclaim host memory.");
		{
			NS::SharedPtr<MTL::BinaryArchive> drop_layers[MAX_READONLY_ARCHIVE_LAYERS];
			bool any_drop = false;
			{
				MutexLock lock(compute_archive_mutex);
				for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
					if (compute_archive_readonly_layers[li]) {
						drop_layers[li] = std::move(compute_archive_readonly_layers[li]);
						any_drop = true;
					}
				}
				compute_archive_readonly_count = 0;
			}
			if (any_drop) {
				NS::SharedPtr<NS::AutoreleasePool> drop_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
				for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
					drop_layers[li].reset();
				}
			}
		}
		_dispatch_compute_archive_release(std::move(to_release), need_serialize);
		return;
	}
	NS::SharedPtr<MTL::BinaryArchive> to_flush;
	uint32_t flush_write_idx = 0;
	uint64_t idle_epoch = 0;
	{
		MutexLock lock(compute_archive_mutex);
		// Invalidate queued writes as soon as the archive's driver becomes active.
		if (compute_archive_activity_this_frame || _compute_archive_has_active_compiles()) {
			compute_archive_activity_this_frame = false;
			compute_archive_idle_frames = 0;
			++compute_archive_activity_epoch;
			return;
		}
		if (!compute_archive || !compute_archive_disk_backed || !compute_archive_dirty) {
			return;
		}
		if (compute_archive_idle_frames < PERSIST_ARCHIVE_FLUSH_IDLE_FRAMES) {
			++compute_archive_idle_frames;
			if (compute_archive_idle_frames < PERSIST_ARCHIVE_FLUSH_IDLE_FRAMES) {
				return;
			}
		}
		to_flush = compute_archive;
		flush_write_idx = compute_archive_write_layer_index;
		idle_epoch = compute_archive_activity_epoch;
	}
	if (!to_flush || flush_write_idx >= MAX_READONLY_ARCHIVE_LAYERS) {
		return;
	}
	String cache_path = metal_archive_layer_path(_pipeline_get_compute_cache_path(), flush_write_idx);
	if (WorkerThreadPool *wtp = WorkerThreadPool::get_singleton()) {
		MutexLock task_lock(archive_task_mutex);
		bool has_active_flush = false;
		for (int64_t i = int64_t(pending_compute_archive_flush_tasks.size()) - 1; i >= 0; --i) {
			const WorkerThreadPool::TaskID tid = pending_compute_archive_flush_tasks[i];
			if (tid == WorkerThreadPool::INVALID_TASK_ID || wtp->is_task_completed(tid)) {
				if (tid != WorkerThreadPool::INVALID_TASK_ID) {
					wtp->wait_for_task_completion(tid);
				}
				pending_compute_archive_flush_tasks.remove_at_unordered(i);
			} else {
				has_active_flush = true;
			}
		}
		if (has_active_flush) {
			return;
		}
		if (archive_tearing_down.load(std::memory_order_acquire)) {
			return;
		}
		MetalArchiveReleaseJob *job = memnew(MetalArchiveReleaseJob);
		job->driver = this;
		job->archive = std::move(to_flush);
		job->cache_path = cache_path;
		job->compute_idle_epoch = idle_epoch;
		job->serialize = true;
		pending_compute_archive_flush_tasks.push_back(
				wtp->add_native_task(&_flush_compute_archive_task_func, job, false, "MetalComputeArchiveFlush"));
		return;
	}
	_serialize_compute_archive_to_path(to_flush.get(), cache_path, idle_epoch);
}

void RenderingDeviceDriverMetal::_release_archive_task_func(void *p_userdata) {
	MetalArchiveReleaseJob *job = static_cast<MetalArchiveReleaseJob *>(p_userdata);
	RenderingDeviceDriverMetal *driver = job->driver;
	const bool did_serialize = job->serialize && !driver->archive_tearing_down.load(std::memory_order_acquire);
	const bool did_release = job->release_archive;
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		if (job->archive) {
			if (did_serialize) {
				driver->_serialize_archive_to_path(job->archive.get(), job->cache_path, job->archive_count);
			} else if (job->serialize) {
				MutexLock lock(driver->archive_mutex);
				if (driver->archive.get() == job->archive.get()) {
					driver->archive_dirty = true;
					driver->archive_dirty_flag.store(true, std::memory_order_release);
				}
			}
			driver->_clear_recorded_render_archive_entries_for(job->archive.get());
			job->archive.reset();
		}
	}
#if defined(IOS_ENABLED)
	if (did_release) {
		driver->_ios_maybe_relief_after_archive_release(false);
	}
#else
	(void)did_release;
#endif
	if (job->serialize) {
		driver->archive_pending_flushes.fetch_sub(1u, std::memory_order_release);
	}
	memdelete(job);
}

void RenderingDeviceDriverMetal::_wait_archive_release_task() {
	MutexLock task_lock(archive_task_mutex);
	WorkerThreadPool *wtp = WorkerThreadPool::get_singleton();
	for (uint32_t i = 0; i < pending_archive_release_tasks.size(); ++i) {
		const WorkerThreadPool::TaskID tid = pending_archive_release_tasks[i];
		if (tid != WorkerThreadPool::INVALID_TASK_ID && wtp != nullptr) {
			wtp->wait_for_task_completion(tid);
		}
	}
	pending_archive_release_tasks.clear();
}

void RenderingDeviceDriverMetal::_dispatch_pipeline_archive_release(NS::SharedPtr<MTL::BinaryArchive> p_archive, bool p_serialize, uint32_t p_archive_count, bool p_is_release) {
	if (!p_archive) {
		return;
	}
	const bool want_serialize = p_serialize &&
			!archive_tearing_down.load(std::memory_order_acquire) &&
			!archive_disk_write_disabled.load(std::memory_order_acquire);
	uint32_t write_idx = 0;
	{
		MutexLock lock(archive_mutex);
		write_idx = archive_write_layer_index;
	}
	const bool can_serialize = want_serialize && write_idx < MAX_READONLY_ARCHIVE_LAYERS;
	String cache_path = can_serialize
			? metal_archive_layer_path(_pipeline_get_cache_path(), write_idx)
			: String();
	if (WorkerThreadPool *wtp = WorkerThreadPool::get_singleton()) {
		MutexLock task_lock(archive_task_mutex);
		bool has_active_release = false;
		for (int64_t i = int64_t(pending_archive_release_tasks.size()) - 1; i >= 0; --i) {
			const WorkerThreadPool::TaskID tid = pending_archive_release_tasks[i];
			if (tid == WorkerThreadPool::INVALID_TASK_ID || wtp->is_task_completed(tid)) {
				if (tid != WorkerThreadPool::INVALID_TASK_ID) {
					wtp->wait_for_task_completion(tid);
				}
				pending_archive_release_tasks.remove_at_unordered(i);
			} else {
				has_active_release = true;
			}
		}
		if (!archive_tearing_down.load(std::memory_order_acquire)) {
			MetalArchiveReleaseJob *job = memnew(MetalArchiveReleaseJob);
			job->driver = this;
			job->archive = std::move(p_archive);
			job->cache_path = cache_path;
			job->archive_count = p_archive_count;
			job->serialize = can_serialize && !has_active_release;
			job->release_archive = p_is_release;
			if (job->serialize) {
				archive_pending_flushes.fetch_add(1u, std::memory_order_acq_rel);
			}
			pending_archive_release_tasks.push_back(
					wtp->add_native_task(&_release_archive_task_func, job, false, "MetalArchiveRelease"));
			return;
		}
	}
	if (can_serialize && !archive_tearing_down.load(std::memory_order_acquire)) {
		_serialize_archive_to_path(p_archive.get(), cache_path, p_archive_count);
	}
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		_clear_recorded_render_archive_entries_for(p_archive.get());
		p_archive.reset();
	}
#if defined(IOS_ENABLED)
	if (p_is_release) {
		_ios_maybe_relief_after_archive_release(false);
	}
#endif
}

void RenderingDeviceDriverMetal::_release_pipeline_archive_if_capped() {
	if (pipeline_cache_mode != PipelineCacheMode::RELEASE_AFTER_WARMUP ||
			archive_tearing_down.load(std::memory_order_acquire) ||
			!archive_active.load(std::memory_order_acquire)) {
		return;
	}
	NS::SharedPtr<MTL::BinaryArchive> to_release;
	bool need_serialize = false;
	uint32_t current_archive_count = 0;
	{
		MutexLock lock(archive_mutex);
		if (!archive || archive_added_pipelines < ARCHIVE_WARMUP_MAX_PIPELINES) {
			return;
		}
		to_release = std::move(archive);
		need_serialize = archive_dirty;
		current_archive_count = archive_count;
		archive_count = 0;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = false;
		archive_activity_this_frame = false;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		archive_released_after_warmup.store(true, std::memory_order_release);
		archive_active.store(false, std::memory_order_release);
	}
	if (!to_release) {
		return;
	}
	if (!need_serialize) {
		_clear_recorded_render_archive_entries_for(to_release.get());
	}
	{
		NS::SharedPtr<MTL::BinaryArchive> drop_layers[MAX_READONLY_ARCHIVE_LAYERS];
		bool any_drop = false;
		{
			MutexLock lock(archive_mutex);
			for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
				if (archive_readonly_layers[li]) {
					drop_layers[li] = std::move(archive_readonly_layers[li]);
					any_drop = true;
				}
			}
			archive_readonly_count = 0;
		}
		if (any_drop) {
			NS::SharedPtr<NS::AutoreleasePool> drop_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
				drop_layers[li].reset();
			}
		}
	}
	print_verbose("Metal: releasing binary pipeline archive immediately upon hitting warmup cap.");
	_dispatch_pipeline_archive_release(std::move(to_release), need_serialize, current_archive_count, true);
}

void RenderingDeviceDriverMetal::_maybe_release_pipeline_archive(uint32_t p_frames_drawn) {
	if (pipeline_cache_mode == PipelineCacheMode::DISABLED ||
			archive_tearing_down.load(std::memory_order_acquire) ||
			!archive_active.load(std::memory_order_acquire)) {
		return;
	}
	if (pipeline_cache_mode == PipelineCacheMode::PERSIST) {
		NS::SharedPtr<MTL::BinaryArchive> to_flush;
		uint32_t current_archive_count = 0;
		{
			MutexLock task_lock(archive_task_mutex);
			WorkerThreadPool *wtp = WorkerThreadPool::get_singleton();
			for (int64_t i = int64_t(pending_archive_release_tasks.size()) - 1; i >= 0; --i) {
				const WorkerThreadPool::TaskID tid = pending_archive_release_tasks[i];
				if (tid == WorkerThreadPool::INVALID_TASK_ID || (wtp && wtp->is_task_completed(tid))) {
					if (tid != WorkerThreadPool::INVALID_TASK_ID && wtp) {
						wtp->wait_for_task_completion(tid);
					}
					pending_archive_release_tasks.remove_at_unordered(i);
				} else {
					return;
				}
			}
		}
		{
			MutexLock lock(archive_mutex);
			if (!archive || !archive_dirty || !archive_disk_enabled.load(std::memory_order_acquire)) {
				return;
			}
			if (archive_activity_this_frame) {
				archive_activity_this_frame = false;
				archive_idle_frames = 0;
				return;
			}
			++archive_idle_frames;
			const uint32_t persist_idle_frames = MAX(archive_warmup_idle_frames, PERSIST_ARCHIVE_FLUSH_IDLE_FRAMES);
			if (archive_idle_frames < persist_idle_frames) {
				return;
			}
			to_flush = archive;
			current_archive_count = archive_count;
			archive_dirty = false;
			archive_dirty_flag.store(false, std::memory_order_release);
			archive_idle_frames = 0;
		}
		if (to_flush) {
			_dispatch_pipeline_archive_release(std::move(to_flush), true, current_archive_count, false);
		}
		return;
	}
	if (pipeline_cache_mode != PipelineCacheMode::RELEASE_AFTER_WARMUP) {
		return;
	}

	NS::SharedPtr<MTL::BinaryArchive> to_release;
	bool need_serialize = false;
	uint32_t current_archive_count = 0;
	{
		MutexLock lock(archive_mutex);
		if (!archive) {
			archive_active.store(false, std::memory_order_release);
			return;
		}
		++archive_open_frames;
		if (archive_activity_this_frame) {
			archive_activity_this_frame = false;
			archive_idle_frames = 0;
		} else {
			++archive_idle_frames;
		}
		const bool had_render_activity = archive_added_pipelines > 0 || archive_count > 0;
		const bool fast_aot_release = tight_4gb_ios && !archive_dirty;
		const uint32_t idle_limit = fast_aot_release ? MIN(archive_warmup_idle_frames, ARCHIVE_WARMUP_IDLE_FRAMES_4GB_IOS_CLEAN) : archive_warmup_idle_frames;
		const uint32_t min_frames_limit = fast_aot_release ? MIN(archive_warmup_min_frames, ARCHIVE_WARMUP_IDLE_FRAMES_4GB_IOS_CLEAN) : archive_warmup_min_frames;
		const uint32_t max_frames_limit = fast_aot_release ? ARCHIVE_WARMUP_MAX_FRAMES_4GB_IOS_CLEAN : ARCHIVE_WARMUP_MAX_FRAMES;
		const bool idle_ready = had_render_activity &&
				archive_idle_frames >= idle_limit &&
				p_frames_drawn >= min_frames_limit;
		const bool ceiling_reached = archive_open_frames >= max_frames_limit;
		const bool pipeline_cap_reached = archive_added_pipelines >= ARCHIVE_WARMUP_MAX_PIPELINES;
		if (!idle_ready && !ceiling_reached && !pipeline_cap_reached) {
			return;
		}
		to_release = std::move(archive);
		need_serialize = archive_dirty;
		current_archive_count = archive_count;
		archive_count = 0;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = false;
		archive_activity_this_frame = false;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		archive_released_after_warmup.store(true, std::memory_order_release);
		archive_active.store(false, std::memory_order_release);
	}

	if (!to_release) {
		return;
	}
	if (!need_serialize) {
		_clear_recorded_render_archive_entries_for(to_release.get());
	}

	_log_pipeline_cache_summary_once("post_warmup");
	print_verbose("Metal: releasing binary pipeline archive after warmup to reclaim host memory.");
	{
		NS::SharedPtr<MTL::BinaryArchive> drop_layers[MAX_READONLY_ARCHIVE_LAYERS];
		bool any_drop = false;
		{
			MutexLock lock(archive_mutex);
			for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
				if (archive_readonly_layers[li]) {
					drop_layers[li] = std::move(archive_readonly_layers[li]);
					any_drop = true;
				}
			}
			archive_readonly_count = 0;
		}
		if (any_drop) {
			NS::SharedPtr<NS::AutoreleasePool> drop_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
				drop_layers[li].reset();
			}
		}
	}
#if defined(IOS_ENABLED)
	(void)_sweep_warm_lazy_libraries(p_frames_drawn, /*p_force_all=*/false);
#endif
	_dispatch_pipeline_archive_release(std::move(to_release), need_serialize, current_archive_count, true);
}

bool RenderingDeviceDriverMetal::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	if (pipeline_cache_mode == PipelineCacheMode::DISABLED) {
		return false;
	}
	_wait_archive_release_task();
	_wait_compute_archive_flush_task();
	archive_tearing_down.store(false, std::memory_order_release);
	archive_disk_enabled.store(true, std::memory_order_release);
	archive_disk_write_disabled.store(false, std::memory_order_release);
	archive_released_after_warmup.store(false, std::memory_order_release);
	archive_ram_released.store(false, std::memory_order_release);
	archive_summary_logged.store(false, std::memory_order_release);
	archive_serialize_failure_warned.store(false, std::memory_order_release);
	compute_archive_disk_enabled.store(true, std::memory_order_release);
	compute_archive_disk_write_disabled.store(false, std::memory_order_release);
	compute_archive_released_after_warmup.store(false, std::memory_order_release);
	compute_archive_ram_released.store(false, std::memory_order_release);
	compute_archive_serialize_failure_warned.store(false, std::memory_order_release);
#if defined(IOS_ENABLED)
	ios_compute_archive_relief_done.store(false, std::memory_order_release);
	ios_render_archive_relief_done.store(false, std::memory_order_release);
#endif

	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	String cache_path = _pipeline_get_cache_path();
	DirAccess::make_dir_recursive_absolute(cache_path.get_base_dir());

	const String aot_dir = OS::get_singleton()->get_environment("ANGE_AOT_METAL_CACHE_DIR");
	const uint64_t max_bytes = _is_archive_cap_enforced() ? archive_max_bytes : UINT64_MAX;

	bool layer_exists[MAX_READONLY_ARCHIVE_LAYERS] = {};
	uint64_t layer_mtimes[MAX_READONLY_ARCHIVE_LAYERS] = {};
	bool layer_is_shipped[MAX_READONLY_ARCHIVE_LAYERS] = {};
	for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
		const String lp = metal_archive_layer_path(cache_path, li);
		const String shipped_lp = aot_dir.is_empty() ? String() : aot_dir.path_join("metal").path_join(lp.get_file());
		if (!shipped_lp.is_empty() && FileAccess::exists(shipped_lp)) {
			layer_exists[li] = true;
			layer_is_shipped[li] = true;
			layer_mtimes[li] = UINT64_MAX;
		} else if (FileAccess::exists(lp)) {
			layer_exists[li] = true;
			layer_mtimes[li] = FileAccess::get_modified_time(lp);
		} else if (FileAccess::exists(lp + ".gen1")) {
			layer_exists[li] = true;
			layer_mtimes[li] = FileAccess::get_modified_time(lp + ".gen1");
		}
	}
	bool layer_overflow = false;
	const uint32_t write_idx = select_archive_write_layer_index(layer_exists, layer_mtimes, layer_is_shipped, MAX_READONLY_ARCHIVE_LAYERS, layer_overflow);
	if (layer_overflow) {
		archive_layer_overflows.fetch_add(1u, std::memory_order_relaxed);
		if (write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
			print_verbose(vformat("Metal render binary archive layers full (%d); rotating oldest delta slot %d for writes.", int(MAX_READONLY_ARCHIVE_LAYERS), int(write_idx)));
		} else {
			print_verbose(vformat("Metal render binary archive layers (%d) are all shipped AOT; mounting all read-only and skipping delta writes.", int(MAX_READONLY_ARCHIVE_LAYERS)));
		}
	}
	NS::SharedPtr<MTL::BinaryArchive> loaded_layers[MAX_READONLY_ARCHIVE_LAYERS];
	uint32_t loaded_layer_count = 0;
	uint64_t total_loaded_bytes = 0;
	for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
		if (!layer_is_shipped[li] && li == write_idx) {
			continue;
		}
		NS::SharedPtr<MTL::BinaryArchive> layer = _load_archive_layer(metal_archive_layer_path(cache_path, li), aot_dir, true, max_bytes, &total_loaded_bytes);
		if (layer) {
			loaded_layers[loaded_layer_count++] = std::move(layer);
		}
	}
	render_archive_loaded_disk_bytes.store(total_loaded_bytes, std::memory_order_relaxed);
	const bool loaded_from_disk = (loaded_layer_count > 0u);

	NS::SharedPtr<MTL::BinaryArchiveDescriptor> empty_desc = NS::TransferPtr(MTL::BinaryArchiveDescriptor::alloc()->init());
	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::BinaryArchive> loaded_archive = NS::TransferPtr(device->newBinaryArchive(empty_desc.get(), &error));
	if (!loaded_archive) {
		return false;
	}
	NS::SharedPtr<MTL::BinaryArchive> replaced_archive;
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	{
		MutexLock lock(archive_mutex);
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			archive_readonly_layers[li] = (li < loaded_layer_count) ? std::move(loaded_layers[li]) : nullptr;
		}
		archive_readonly_count = loaded_layer_count;
		archive_write_layer_index = write_idx;
		replaced_archive = std::move(archive);
		archive = std::move(loaded_archive);
		dropped_entries = std::move(archive_recorded_entries);
		archive_recorded_entries.clear();
		archive_recorded_owner = archive.get();
		archive_committed_entry_count = 0;
		archive_committed_path = String();
		archive_recorded_overflowed = false;
		archive_count = 1;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = loaded_from_disk;
		archive_activity_this_frame = false;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		archive_active.store(true, std::memory_order_release);
	}
	replaced_archive.reset();
	dropped_entries.clear();
	_ensure_compute_archive(true);
	return true;
}

void RenderingDeviceDriverMetal::pipeline_cache_free() {
	const bool finish_persist_archives = archive_disk_enabled.exchange(false, std::memory_order_acq_rel) &&
			pipeline_cache_mode == PipelineCacheMode::PERSIST;
	compute_archive_disk_enabled.store(false, std::memory_order_release);
	archive_tearing_down.store(true, std::memory_order_release);
	_wait_archive_release_task();
	_wait_compute_archive_flush_task();
	NS::SharedPtr<MTL::BinaryArchive> to_release;
	NS::SharedPtr<MTL::BinaryArchive> layers_to_release[MAX_READONLY_ARCHIVE_LAYERS];
	NS::SharedPtr<MTL::BinaryArchive> compute_to_release;
	NS::SharedPtr<MTL::BinaryArchive> compute_layers_to_release[MAX_READONLY_ARCHIVE_LAYERS];
	bool persist_render_archive = false;
	uint32_t render_write_idx = 0;
	uint32_t render_archive_count = 0;
	bool persist_compute_archive = false;
	uint32_t compute_write_idx = 0;
	bool any_release = false;
	{
		MutexLock lock(archive_mutex);
		// With layered archives, the writable archive is always a fresh delta layer
		// targeting archive_write_layer_index (never overwriting read-only layer 0).
		// Flush here as a safety net if pipeline_cache_serialize() did not already flush it.
		persist_render_archive = finish_persist_archives && archive_dirty;
		render_write_idx = archive_write_layer_index;
		render_archive_count = archive_count;
		to_release = std::move(archive);
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			if (archive_readonly_layers[li]) {
				layers_to_release[li] = std::move(archive_readonly_layers[li]);
				any_release = true;
			}
		}
		archive_readonly_count = 0;
		archive_write_layer_index = 0;
		archive_count = 0;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = false;
		archive_activity_this_frame = false;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		archive_active.store(false, std::memory_order_release);
	}
	{
		MutexLock lock(compute_archive_mutex);
		// BUG-M3: Do not suppress exit flush when read-only layers were loaded from disk;
		// compute_archive is a fresh writable delta layer targeting compute_write_idx.
		persist_compute_archive = finish_persist_archives && compute_archive_disk_backed &&
				compute_archive_dirty;
		compute_write_idx = compute_archive_write_layer_index;
		compute_to_release = std::move(compute_archive);
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			if (compute_archive_readonly_layers[li]) {
				compute_layers_to_release[li] = std::move(compute_archive_readonly_layers[li]);
				any_release = true;
			}
		}
		compute_archive_readonly_count = 0;
		compute_archive_write_layer_index = 0;
		compute_archive_known_keys.clear();
		compute_archive_added_pipelines = 0;
		compute_archive_idle_frames = 0;
		compute_archive_open_frames = 0;
		compute_archive_activity_this_frame = false;
		compute_archive_dirty = false;
		compute_archive_loaded_from_disk = false;
		compute_archive_disk_backed = false;
		compute_archive_released_after_warmup.store(false, std::memory_order_release);
		compute_archive_active.store(false, std::memory_order_release);
	}
	if (persist_render_archive && to_release && render_write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
		_serialize_archive_to_path(to_release.get(), metal_archive_layer_path(_pipeline_get_cache_path(), render_write_idx), render_archive_count);
	}
	_clear_recorded_render_archive_entries_for(nullptr);
	if (persist_compute_archive && compute_to_release && compute_write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
		_serialize_compute_archive_to_path(compute_to_release.get(), metal_archive_layer_path(_pipeline_get_compute_cache_path(), compute_write_idx));
	}
	_log_pipeline_cache_summary_once("teardown");
	if (to_release || compute_to_release || any_release) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		to_release.reset();
		compute_to_release.reset();
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			layers_to_release[li].reset();
			compute_layers_to_release[li].reset();
		}
	}
}

size_t RenderingDeviceDriverMetal::pipeline_cache_query_size() {
	uint64_t total_units = 0;
	{
		MutexLock lock(archive_mutex);
		total_units += (archive_count > 0 ? archive_count : 1u) + (archive_dirty ? 1u : 0u);
	}
	{
		MutexLock lock(compute_archive_mutex);
		total_units += compute_archive_added_pipelines + (compute_archive_dirty ? 1u : 0u);
	}
	return static_cast<size_t>(total_units) * 1024u;
}

Vector<uint8_t> RenderingDeviceDriverMetal::pipeline_cache_serialize() {
	// Compute archive writes use the idle window, with a final dirty write in
	// pipeline_cache_free(). The generic RD save task only writes the render archive.
	// BUG-155B: In RELEASE_AFTER_WARMUP mode, binary archive persistence is owned
	// by background post-warmup release (_maybe_release_pipeline_archive). Running
	// MTLBinaryArchive::serializeToURL synchronously during RenderingDevice::finalize()
	// materializes the full archive on top of the live heap (+1.2 GB exit RSS spike).
	if (archive_tearing_down.load(std::memory_order_acquire) ||
			pipeline_cache_mode != PipelineCacheMode::PERSIST) {
		return Vector<uint8_t>();
	}
	NS::SharedPtr<MTL::BinaryArchive> local_archive;
	uint32_t local_archive_count = 0;
	bool was_dirty = false;
	uint32_t render_write_idx = 0;
	{
		MutexLock lock(archive_mutex);
		// BUG-M3: With layered archives, the writable archive is always a fresh delta layer
		// targeting archive_write_layer_index (.delta/.delta2/.delta3 when layer 0 was loaded).
		was_dirty = archive && archive_dirty;
		if (was_dirty) {
			local_archive = archive;
			local_archive_count = archive_count;
			render_write_idx = archive_write_layer_index;
			archive_dirty = false;
			archive_dirty_flag.store(false, std::memory_order_release);
		}
	}
	if (local_archive && was_dirty && render_write_idx < MAX_READONLY_ARCHIVE_LAYERS) {
		archive_pending_flushes.fetch_add(1u, std::memory_order_acq_rel);
		String render_path = metal_archive_layer_path(_pipeline_get_cache_path(), render_write_idx);
		_serialize_archive_to_path(local_archive.get(), render_path, local_archive_count);
		archive_pending_flushes.fetch_sub(1u, std::memory_order_release);
	}
	return Vector<uint8_t>();
}

bool RenderingDeviceDriverMetal::pipeline_cache_has_active_compiles() const {
	return compute_archive_active_compiles.load(std::memory_order_acquire) > 0u ||
			archive_pending_flushes.load(std::memory_order_acquire) > 0u;
}

bool RenderingDeviceDriverMetal::pipeline_cache_release_ram() {
	if (archive_tearing_down.load(std::memory_order_acquire) || pipeline_cache_has_active_compiles()) {
		return false;
	}
	_wait_archive_release_task();
	_wait_compute_archive_flush_task();

	NS::SharedPtr<MTL::BinaryArchive> render_to_release;
	NS::SharedPtr<MTL::BinaryArchive> render_layers_to_release[MAX_READONLY_ARCHIVE_LAYERS];
	LocalVector<RecordedRenderArchiveEntry> dropped_entries;
	NS::SharedPtr<MTL::BinaryArchive> compute_to_release;
	NS::SharedPtr<MTL::BinaryArchive> compute_layers_to_release[MAX_READONLY_ARCHIVE_LAYERS];
	bool released_any = false;
	{
		MutexLock lock(archive_mutex);
		if (archive) {
			render_to_release = std::move(archive);
			released_any = true;
		}
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			if (archive_readonly_layers[li]) {
				render_layers_to_release[li] = std::move(archive_readonly_layers[li]);
				released_any = true;
			}
		}
		if (!archive_recorded_entries.is_empty()) {
			dropped_entries = std::move(archive_recorded_entries);
			archive_recorded_entries.clear();
			released_any = true;
		}
		archive_recorded_owner = nullptr;
		archive_committed_entry_count = 0;
		archive_committed_path = String();
		archive_recorded_overflowed = false;
		archive_readonly_count = 0;
		archive_count = 0;
		archive_added_pipelines = 0;
		archive_added_compute_pipelines = 0;
		archive_dirty = false;
		archive_dirty_flag.store(false, std::memory_order_release);
		archive_loaded_from_disk = false;
		archive_activity_this_frame = false;
		archive_idle_frames = 0;
		archive_open_frames = 0;
		// Transient RAM release: do NOT permanently poison archive_released_after_warmup,
		// so subsequent world transitions can still reuse on-disk binary archive layers
		// after cooldown without unbounded RSS growth. Store frame BEFORE release flag.
		archive_ram_released_frame.store(last_segment_frame.load(std::memory_order_acquire), std::memory_order_relaxed);
		archive_ram_released.store(true, std::memory_order_release);
		archive_active.store(false, std::memory_order_release);
	}
	{
		MutexLock lock(compute_archive_mutex);
		if (compute_archive) {
			compute_to_release = std::move(compute_archive);
			released_any = true;
		}
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			if (compute_archive_readonly_layers[li]) {
				compute_layers_to_release[li] = std::move(compute_archive_readonly_layers[li]);
				released_any = true;
			}
		}
		compute_archive_readonly_count = 0;
		compute_archive_known_keys.clear();
		compute_archive_added_pipelines = 0;
		compute_archive_idle_frames = 0;
		compute_archive_open_frames = 0;
		compute_archive_activity_this_frame = false;
		compute_archive_dirty = false;
		compute_archive_loaded_from_disk = false;
		compute_archive_disk_backed = false;
		compute_archive_ram_released_frame.store(last_segment_frame.load(std::memory_order_acquire), std::memory_order_relaxed);
		compute_archive_ram_released.store(true, std::memory_order_release);
		compute_archive_active.store(false, std::memory_order_release);
	}
	if (released_any) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		render_to_release.reset();
		compute_to_release.reset();
		dropped_entries.clear();
		for (uint32_t li = 0; li < MAX_READONLY_ARCHIVE_LAYERS; ++li) {
			render_layers_to_release[li].reset();
			compute_layers_to_release[li].reset();
		}
		_log_pipeline_cache_summary_once("release_ram");
		print_verbose("Metal: released in-memory binary pipeline archives on demand.");
	}
	return released_any;
}

uint64_t RenderingDeviceDriverMetal::shader_trim_cached_ir() {
	if (pipeline_cache_has_active_compiles()) {
		return 0;
	}
	uint64_t freed_bytes = 0;
	LocalVector<MDRenderShader *> cleared_shaders;
	{
		MutexLock list_lock(frag_compressed_shaders_mutex);
		for (MDRenderShader *shader : frag_compressed_shaders) {
			if (shader == nullptr) {
				continue;
			}
			// Keep compressed fragment MSL for multi-MRT / framebuffer-fetch shaders
			// (needed for subpass [[color(N)]] slot remapping) and for shaders that have
			// not yet produced a cached PSO.
			if (!shader->has_cached_pso.load(std::memory_order_acquire) ||
					shader->uses_framebuffer_fetch ||
					shader->fragment_output_mask > 1u) {
				continue;
			}
			MutexLock shader_lock(shader->remapped_frag_mutex);
			if (!shader->remapped_frag_slot_cache.is_empty()) {
				continue;
			}
			if (!shader->frag_compressed_code.is_empty()) {
				freed_bytes += uint64_t(shader->frag_compressed_code.size());
				shader->frag_compressed_code.clear();
				shader->frag_code_decompressed_size = 0;
				shader->frag_source_size = 0;
			}
			cleared_shaders.push_back(shader);
		}
		for (uint32_t i = 0; i < cleared_shaders.size(); ++i) {
			frag_compressed_shaders.erase(cleared_shaders[i]);
		}
	}
	if (freed_bytes > 0) {
		print_verbose(vformat("Metal: trimmed %d bytes of cached fragment MSL across %d shaders.", int64_t(freed_bytes), int64_t(cleared_shaders.size())));
	}
	return freed_bytes;
}

void RenderingDeviceDriverMetal::pipeline_cache_wait_pending_tasks() {
	_wait_archive_release_task();
	_wait_compute_archive_flush_task();
}

#pragma mark - Rendering

// ----- SUBPASS -----

RDD::RenderPassID RenderingDeviceDriverMetal::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	PixelFormats &pf = *pixel_formats;

	size_t subpass_count = p_subpasses.size();

#ifdef DEV_ENABLED
	// This loop validates the assumption that Godot configures subpass N is
	// dependent on all prior subpasses (transitively).
	for (uint32_t i = 0; i < p_subpass_dependencies.size(); i++) {
		const SubpassDependency &dep = p_subpass_dependencies[i];
		// If this asserts, then MDCommandBuffer::render_next_subpass will need
		// to be updated, as it assumes subpass N must complete before N+1 starts.
		DEV_ASSERT(dep.src_subpass < dep.dst_subpass && "unimplemented: subpass dependency not covered by the sequential subpass fence chain");
	}
#endif

	LocalVector<MDSubpass> subpasses;
	subpasses.resize(subpass_count);
	for (uint32_t i = 0; i < subpass_count; i++) {
		MDSubpass &subpass = subpasses[i];
		subpass.subpass_index = i;
		subpass.view_count = p_view_count;
		subpass.input_references = p_subpasses[i].input_references;
		subpass.color_references = p_subpasses[i].color_references;
		subpass.depth_stencil_reference = p_subpasses[i].depth_stencil_reference;
		subpass.resolve_references = p_subpasses[i].resolve_references;
		subpass.depth_resolve_reference = p_subpasses[i].depth_resolve_reference;
	}

	static const MTL::LoadAction LOAD_ACTIONS[] = {
		MTL::LoadActionLoad, // ATTACHMENT_LOAD_OP_LOAD
		MTL::LoadActionClear, // ATTACHMENT_LOAD_OP_CLEAR
		MTL::LoadActionDontCare, // ATTACHMENT_LOAD_OP_DONT_CARE
	};

	static const MTL::StoreAction STORE_ACTIONS[] = {
		MTL::StoreActionStore, // ATTACHMENT_STORE_OP_STORE
		MTL::StoreActionDontCare, // ATTACHMENT_STORE_OP_DONT_CARE
	};

	LocalVector<MDAttachment> attachments;
	attachments.resize(p_attachments.size());

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const Attachment &a = p_attachments[i];
		MDAttachment &mda = attachments[i];
		mda.index = i;
		MTL::PixelFormat format = pf.getMTLPixelFormat(a.format);
		mda.format = format;
		if (a.samples > TEXTURE_SAMPLES_1) {
			mda.samples = (*device_properties).find_nearest_supported_sample_count(a.samples);
		}
		mda.loadAction = LOAD_ACTIONS[a.load_op];
		mda.storeAction = STORE_ACTIONS[a.store_op];
		bool is_depth = pf.isDepthFormat(format);
		if (is_depth) {
			mda.type |= MDAttachmentType::Depth;
		}
		bool is_stencil = pf.isStencilFormat(format);
		if (is_stencil) {
			mda.type |= MDAttachmentType::Stencil;
			mda.stencilLoadAction = LOAD_ACTIONS[a.stencil_load_op];
			mda.stencilStoreAction = STORE_ACTIONS[a.stencil_store_op];
		}
		if (!is_depth && !is_stencil) {
			mda.type |= MDAttachmentType::Color;
		}
	}
	const bool allow_tile_fusion = device->supportsFamily(MTL::GPUFamilyApple2) &&
			(OS::get_singleton() == nullptr || OS::get_singleton()->get_environment("GODOT_MTL_DISABLE_FBFETCH") != "1");
	MDRenderPass *obj = memnew(MDRenderPass(std::move(attachments), std::move(subpasses), allow_tile_fusion));
	return RenderPassID(obj);
}

void RenderingDeviceDriverMetal::render_pass_free(RenderPassID p_render_pass) {
	MDRenderPass *obj = (MDRenderPass *)(p_render_pass.id);
	if (obj) {
		memdelete(obj);
	}
}

// ----- COMMANDS -----

void RenderingDeviceDriverMetal::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_begin_pass(p_render_pass, p_framebuffer, p_cmd_buffer_type, p_rect, p_clear_values);
}

void RenderingDeviceDriverMetal::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_end_pass();
}

void RenderingDeviceDriverMetal::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_next_subpass();
}

void RenderingDeviceDriverMetal::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_set_viewport(p_viewports);
}

void RenderingDeviceDriverMetal::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_set_scissor(p_scissors);
}

void RenderingDeviceDriverMetal::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_clear_attachments(p_attachment_clears, p_rects);
}

void RenderingDeviceDriverMetal::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->bind_pipeline(p_pipeline);
}

void RenderingDeviceDriverMetal::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_bind_uniform_sets(p_uniform_sets, p_shader, p_first_set_index, p_set_count, p_dynamic_offsets);
}

void RenderingDeviceDriverMetal::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw(p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverMetal::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw_indexed(p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverMetal::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw_indexed_indirect(p_indirect_buffer, p_offset, p_draw_count, p_stride);
}

void RenderingDeviceDriverMetal::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw_indexed_indirect_count(p_indirect_buffer, p_offset, p_count_buffer, p_count_buffer_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverMetal::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw_indirect(p_indirect_buffer, p_offset, p_draw_count, p_stride);
}

void RenderingDeviceDriverMetal::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_draw_indirect_count(p_indirect_buffer, p_offset, p_count_buffer, p_count_buffer_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverMetal::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_bind_vertex_buffers(p_binding_count, p_buffers, p_offsets, p_dynamic_offsets);
}

void RenderingDeviceDriverMetal::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_bind_index_buffer(p_buffer, p_format, p_offset);
}

void RenderingDeviceDriverMetal::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->render_set_blend_constants(p_constants);
}

void RenderingDeviceDriverMetal::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	if (!Math::is_equal_approx(p_width, 1.0f)) {
		ERR_FAIL_MSG("Setting line widths other than 1.0 is not supported by the Metal rendering driver.");
	}
}

// ----- PIPELINE -----

RenderingDeviceDriverMetal::Result<NS::SharedPtr<MTL::Function>> RenderingDeviceDriverMetal::_create_function(MDLibrary *p_library, NS::String *p_name, VectorView<PipelineSpecializationConstant> &p_specialization_constants) {
	NS::SharedPtr<MTL::Library> library = p_library->acquire_library();
	if (!library) {
		NS::Error *lib_err = p_library->get_error();
		const char *shader_name = p_library->get_debug_name();
		const char *err_desc = (lib_err != nullptr && lib_err->localizedDescription() != nullptr && lib_err->localizedDescription()->utf8String() != nullptr)
				? lib_err->localizedDescription()->utf8String()
				: "unknown error";
		ERR_FAIL_V_MSG(ERR_CANT_CREATE, vformat("Failed to compile Metal library for shader '%s': %s", String::utf8(shader_name), String::utf8(err_desc)));
	}

	MTL::Function *function = library->newFunction(p_name);
	ERR_FAIL_NULL_V_MSG(function, ERR_CANT_CREATE, "No function named main0");

	NS::Dictionary *constants_dict = function->functionConstantsDictionary();
	if (constants_dict->count() == 0) {
		return NS::TransferPtr(function);
	}

	LocalVector<MTL::FunctionConstant *> constants;
	NS::Enumerator<NS::String> *keys = constants_dict->keyEnumerator<NS::String>();
	while (NS::String *key = keys->nextObject()) {
		constants.push_back(constants_dict->object<MTL::FunctionConstant>(key));
	}

	// Check if already sorted by index.
	bool is_sorted = true;
	for (NS::UInteger i = 1; i < constants.size(); i++) {
		MTL::FunctionConstant *prev = constants[i - 1];
		MTL::FunctionConstant *curr = constants[i];
		if (prev->index() > curr->index()) {
			is_sorted = false;
			break;
		}
	}

	if (!is_sorted) {
		struct Comparator {
			bool operator()(const MTL::FunctionConstant *p, const MTL::FunctionConstant *q) const {
				return p->index() < q->index();
			}
		};

		constants.sort_custom<Comparator>();
	}

	// Build a sorted list of specialization constants by constant_id.
	uint32_t *indexes = (uint32_t *)alloca(p_specialization_constants.size() * sizeof(uint32_t));
	for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
		indexes[i] = i;
	}
	std::sort(indexes, &indexes[p_specialization_constants.size()], [&](int a, int b) {
		return p_specialization_constants[a].constant_id < p_specialization_constants[b].constant_id;
	});

	NS::SharedPtr<MTL::FunctionConstantValues> constantValues = NS::TransferPtr(MTL::FunctionConstantValues::alloc()->init());

	// Merge the sorted constants from the function with the sorted user constants.
	NS::UInteger i = 0;
	uint32_t j = 0;
	while (i < constants.size() && j < p_specialization_constants.size()) {
		MTL::FunctionConstant *curr = (MTL::FunctionConstant *)constants[i];
		const PipelineSpecializationConstant &sc = p_specialization_constants[indexes[j]];
		if (curr->index() == sc.constant_id) {
			switch (curr->type()) {
				case MTL::DataTypeBool:
				case MTL::DataTypeFloat:
				case MTL::DataTypeInt:
				case MTL::DataTypeUInt: {
					constantValues->setConstantValue(&sc.int_value, curr->type(), sc.constant_id);
				} break;
				default:
					ERR_FAIL_V_MSG(NS::TransferPtr(function), "Invalid specialization constant type");
			}
			i++;
			j++;
		} else if (curr->index() < sc.constant_id) {
			i++;
		} else {
			j++;
		}
	}

	// Handle R32UI_ALIGNMENT_CONSTANT_ID if present.
	if (i < constants.size()) {
		MTL::FunctionConstant *curr = constants[i];
		if (curr->index() == R32UI_ALIGNMENT_CONSTANT_ID) {
			uint32_t alignment = 16; // TODO(sgc): is this always correct?
			constantValues->setConstantValue(&alignment, curr->type(), curr->index());
			i++;
		}
	}

	NS::Error *err = nullptr;
	function->release();
	function = library->newFunction(p_name, constantValues.get(), &err);
	ERR_FAIL_NULL_V_MSG(function, ERR_CANT_CREATE, String("specialized function failed: ") + (err ? err->localizedDescription()->utf8String() : "unknown error"));

	return NS::TransferPtr(function);
}

// RDD::PolygonCullMode == MTL::CullMode.
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_DISABLED, MTL::CullModeNone));
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_FRONT, MTL::CullModeFront));
static_assert(ENUM_MEMBERS_EQUAL(RDD::POLYGON_CULL_BACK, MTL::CullModeBack));

// RDD::StencilOperation == MTL::StencilOperation.
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_KEEP, MTL::StencilOperationKeep));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_ZERO, MTL::StencilOperationZero));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_REPLACE, MTL::StencilOperationReplace));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INCREMENT_AND_CLAMP, MTL::StencilOperationIncrementClamp));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_DECREMENT_AND_CLAMP, MTL::StencilOperationDecrementClamp));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INVERT, MTL::StencilOperationInvert));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_INCREMENT_AND_WRAP, MTL::StencilOperationIncrementWrap));
static_assert(ENUM_MEMBERS_EQUAL(RDD::STENCIL_OP_DECREMENT_AND_WRAP, MTL::StencilOperationDecrementWrap));

// RDD::BlendOperation == MTL::BlendOperation.
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_ADD, MTL::BlendOperationAdd));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_SUBTRACT, MTL::BlendOperationSubtract));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_REVERSE_SUBTRACT, MTL::BlendOperationReverseSubtract));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_MINIMUM, MTL::BlendOperationMin));
static_assert(ENUM_MEMBERS_EQUAL(RDD::BLEND_OP_MAXIMUM, MTL::BlendOperationMax));

std::atomic<uint64_t> RenderingDeviceDriverMetal::total_render_pso_cache_hits{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_render_pso_cache_misses{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_pso_cache_hits{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_pso_cache_misses{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_pso_cache_evictions{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_libraries_released{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_render_libraries_released{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_lazy_libraries_unloaded{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_archive_hits{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_archive_misses{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_compute_archive_additions{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_render_archive_hits{ 0 };
std::atomic<uint64_t> RenderingDeviceDriverMetal::total_render_archive_misses{ 0 };

void RenderingDeviceDriverMetal::_track_warm_lazy_library(const std::shared_ptr<MDLibrary> &p_lib, bool p_is_render) {
	if (!p_lib || !p_lib->is_lazy_library() || !p_lib->is_library_loading_or_loaded()) {
		return;
	}
	const uint32_t current_frame = last_segment_frame.load(std::memory_order_relaxed);
	p_lib->mark_used_frame(current_frame);

	LocalVector<std::shared_ptr<MDLibrary>> temp_refs;
	LocalVector<WarmLazyLibraryEvict> to_evict;
	{
		MutexLock lock(warm_lazy_libraries_mutex);
		LocalVector<WarmLazyLibraryEntry> &queue = p_is_render ? warm_render_lazy_libraries : warm_lazy_libraries;
		const bool hold_render_for_archive = p_is_render &&
				(archive_dirty_flag.load(std::memory_order_acquire) ||
						archive_pending_flushes.load(std::memory_order_acquire) > 0u);
		const uint32_t max_warm = p_is_render
				? _max_warm_render_lazy_libraries(hold_render_for_archive)
				: _max_warm_lazy_libraries();
		temp_refs.reserve(queue.size());
		uint32_t write_idx = 0;
		for (uint32_t i = 0; i < queue.size(); ++i) {
			std::shared_ptr<MDLibrary> locked = queue[i].library.lock();
			if (!locked) {
				continue;
			}
			if (locked.get() == p_lib.get()) {
				temp_refs.push_back(std::move(locked));
				continue;
			}
			temp_refs.push_back(std::move(locked));
			if (write_idx != i) {
				queue[write_idx] = std::move(queue[i]);
			}
			++write_idx;
		}
		queue.resize(write_idx);
		queue.push_back({ p_lib });

		if (queue.size() > max_warm) {
			const uint32_t excess = queue.size() - max_warm;
			to_evict.reserve(excess);
			for (uint32_t i = 0; i < excess; ++i) {
				if (std::shared_ptr<MDLibrary> locked = queue[i].library.lock()) {
					to_evict.push_back({ std::move(locked), p_is_render, false });
				}
			}
			const uint32_t remaining = queue.size() - excess;
			for (uint32_t i = 0; i < remaining; ++i) {
				queue[i] = std::move(queue[i + excess]);
			}
			queue.resize(remaining);
		}
	}

	if (!to_evict.is_empty() || !temp_refs.is_empty()) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		for (const WarmLazyLibraryEvict &evict : to_evict) {
			if (evict.library && evict.library->retire_ready_nonblocking() && evict.library->release_loaded_library()) {
				if (evict.is_render) {
					total_render_libraries_released.fetch_add(1, std::memory_order_relaxed);
				}
				total_lazy_libraries_unloaded.fetch_add(1, std::memory_order_relaxed);
			}
		}
		to_evict.clear();
		temp_refs.clear();
	}
}

bool RenderingDeviceDriverMetal::_sweep_warm_lazy_libraries(uint32_t p_frames_drawn, bool p_force_all) {
	LocalVector<std::shared_ptr<MDLibrary>> temp_refs;
	LocalVector<WarmLazyLibraryEvict> to_evict;
	{
		MutexLock lock(warm_lazy_libraries_mutex);
		if (!warm_lazy_libraries.is_empty() || !warm_render_lazy_libraries.is_empty()) {
			temp_refs.reserve(warm_lazy_libraries.size() + warm_render_lazy_libraries.size());
			auto sweep_queue = [&](LocalVector<WarmLazyLibraryEntry> &r_queue, uint32_t p_idle_frames, bool p_is_render) {
				uint32_t write_idx = 0;
				uint32_t evicted_here = 0;
				for (uint32_t i = 0; i < r_queue.size(); ++i) {
					std::shared_ptr<MDLibrary> locked = r_queue[i].library.lock();
					if (!locked) {
						continue;
					}
					const uint32_t used_frame = locked->get_last_used_frame();
					const bool idle_expired = p_force_all ||
							(p_frames_drawn >= used_frame && (p_frames_drawn - used_frame) >= p_idle_frames);
					if (idle_expired && (p_force_all || (evicted_here < LAZY_LIB_MAX_EVICTS_PER_FRAME && locked->retire_ready_nonblocking()))) {
						to_evict.push_back({ std::move(locked), p_is_render, false });
						++evicted_here;
						continue;
					}
					temp_refs.push_back(std::move(locked));
					if (write_idx != i) {
						r_queue[write_idx] = std::move(r_queue[i]);
					}
					++write_idx;
				}
				r_queue.resize(write_idx);
			};
			sweep_queue(warm_lazy_libraries, LAZY_LIB_IDLE_FRAMES, false);
			const bool hold_render_for_archive = !p_force_all &&
					(archive_dirty_flag.load(std::memory_order_acquire) ||
							archive_pending_flushes.load(std::memory_order_acquire) > 0u);
			if (!hold_render_for_archive) {
				sweep_queue(warm_render_lazy_libraries, RENDER_LAZY_LIB_IDLE_FRAMES, true);
			}
		}
	}
	const uint32_t prewarm_idle_frames = _prewarmed_compute_idle_frames();
	{
		MutexLock lock(_shader_cache_lock);
		if (!_prewarmed_libraries.is_empty()) {
			uint32_t evicted_prewarm = 0;
			const uint32_t max_prewarm_evicts = p_force_all ? UINT32_MAX : _max_prewarm_evicts_per_frame();
			LocalVector<SHA256Digest> prewarm_keys_to_erase;
			for (KeyValue<SHA256Digest, std::shared_ptr<MDLibrary>> &kv : _prewarmed_libraries) {
				if (evicted_prewarm >= max_prewarm_evicts) {
					break;
				}
				const std::shared_ptr<MDLibrary> &lib = kv.value;
				if (!lib || !lib->is_library_loaded()) {
					if (p_force_all) {
						prewarm_keys_to_erase.push_back(kv.key);
					}
					continue;
				}
				const uint32_t used_frame = lib->get_last_used_frame();
				const bool idle_expired = p_force_all ||
						(p_frames_drawn >= used_frame && (p_frames_drawn - used_frame) >= prewarm_idle_frames);
				if (idle_expired && lib->retire_ready_nonblocking()) {
					to_evict.push_back({ lib, false, true });
					prewarm_keys_to_erase.push_back(kv.key);
					++evicted_prewarm;
				}
			}
			// Erase evicted prewarm entries cleanly while to_evict keeps a strong reference
			// alive until outside _shader_cache_lock (~MDLibrary calls shader_cache_free_entry).
			for (const SHA256Digest &erase_key : prewarm_keys_to_erase) {
				_prewarmed_libraries.erase(erase_key);
			}
			if (!prewarm_keys_to_erase.is_empty()) {
				for (uint32_t i = 0; i < _prewarmed_order.size();) {
					bool erased = false;
					for (const SHA256Digest &erase_key : prewarm_keys_to_erase) {
						if (memcmp(_prewarmed_order[i].data, erase_key.data, sizeof(erase_key.data)) == 0) {
							erased = true;
							break;
						}
					}
					if (erased) {
						_prewarmed_order.remove_at(i);
					} else {
						++i;
					}
				}
			}
		}
	}

	uint32_t released_count = 0;
	bool need_autorelease_pool = !to_evict.is_empty();
	if (!need_autorelease_pool && !temp_refs.is_empty()) {
		for (const std::shared_ptr<MDLibrary> &ref : temp_refs) {
			if (ref.use_count() == 1) {
				need_autorelease_pool = true;
				break;
			}
		}
	}
	if (need_autorelease_pool) {
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		for (const WarmLazyLibraryEvict &evict : to_evict) {
			if (!evict.library) {
				continue;
			}
			if (!p_force_all) {
				const uint32_t idle_frames = evict.is_render
						? RENDER_LAZY_LIB_IDLE_FRAMES
						: (evict.is_prewarm ? prewarm_idle_frames : LAZY_LIB_IDLE_FRAMES);
				const uint32_t used_frame = evict.library->get_last_used_frame();
				if (p_frames_drawn < used_frame || (p_frames_drawn - used_frame) < idle_frames) {
					continue;
				}
			}
			if (evict.library->release_loaded_library()) {
				++released_count;
				if (evict.is_render) {
					total_render_libraries_released.fetch_add(1, std::memory_order_relaxed);
				}
				total_lazy_libraries_unloaded.fetch_add(1, std::memory_order_relaxed);
			}
		}
		to_evict.clear();
		temp_refs.clear();
	} else {
		temp_refs.clear();
	}
	return released_count > 0;
}

void RenderingDeviceDriverMetal::_register_local_driver() {
	LocalDriverRegistry &reg = get_local_driver_registry();
	MutexLock lock(reg.mutex);
	if (!local_driver_registered) {
		reg.drivers.push_back(this);
		reg.count.store(reg.drivers.size(), std::memory_order_release);
		local_driver_registered = true;
	}
}

void RenderingDeviceDriverMetal::_unregister_local_driver() {
	LocalDriverRegistry &reg = get_local_driver_registry();
	MutexLock lock(reg.mutex);
	if (local_driver_registered) {
		const int64_t idx = reg.drivers.find(this);
		if (idx >= 0) {
			reg.drivers.remove_at_unordered(idx);
		}
		reg.count.store(reg.drivers.size(), std::memory_order_release);
		local_driver_registered = false;
	}
}

void RenderingDeviceDriverMetal::_tick_local_idle_maintenance() {
	if (archive_tearing_down.load(std::memory_order_acquire)) {
		return;
	}
	const uint32_t tick_frame = last_segment_frame.fetch_add(1u, std::memory_order_relaxed) + 1u;
	_maybe_release_pipeline_archive(tick_frame);
	_maybe_flush_compute_archive();
	(void)_sweep_warm_lazy_libraries(tick_frame, false);
#if defined(IOS_ENABLED)
	_ios_maybe_relief_after_cold_pso_burst(tick_frame);
#endif
	if (allocator != nullptr) {
		_trim_arg_buffer_arena_idle();
		allocator->trim_idle();
	}
}

static _FORCE_INLINE_ uint32_t _metal_float_bits(float p_val) {
	uint32_t bits = 0;
	memcpy(&bits, &p_val, sizeof(bits));
	return bits;
}

static _FORCE_INLINE_ uint32_t _metal_spec_const_bits(const RDD::PipelineSpecializationConstant &p_sc) {
	switch (p_sc.type) {
		case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
			return p_sc.bool_value ? 1u : 0u;
		case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
			return _metal_float_bits(p_sc.float_value);
		case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
		default:
			return p_sc.int_value;
	}
}

bool RenderingDeviceDriverMetal::RenderPipelineCacheKey::operator==(const RenderPipelineCacheKey &p_rhs) const {
	if (cached_hash != p_rhs.cached_hash ||
			shader_id != p_rhs.shader_id ||
			vertex_format_id != p_rhs.vertex_format_id ||
			frag_slot_remap_key != p_rhs.frag_slot_remap_key ||
			render_primitive != p_rhs.render_primitive ||
			dynamic_state != p_rhs.dynamic_state ||
			color_format_count != p_rhs.color_format_count ||
			depth_format != p_rhs.depth_format ||
			stencil_format != p_rhs.stencil_format ||
			raster_flags != p_rhs.raster_flags ||
			cull_mode != p_rhs.cull_mode ||
			front_face != p_rhs.front_face ||
			depth_bias_constant_bits != p_rhs.depth_bias_constant_bits ||
			depth_bias_slope_bits != p_rhs.depth_bias_slope_bits ||
			depth_bias_clamp_bits != p_rhs.depth_bias_clamp_bits ||
			patch_control_points != p_rhs.patch_control_points ||
			sample_count != p_rhs.sample_count ||
			msaa_flags != p_rhs.msaa_flags ||
			depth_stencil_flags != p_rhs.depth_stencil_flags ||
			depth_compare_op != p_rhs.depth_compare_op ||
			front_fail != p_rhs.front_fail ||
			front_pass != p_rhs.front_pass ||
			front_depth_fail != p_rhs.front_depth_fail ||
			front_compare != p_rhs.front_compare ||
			front_compare_mask != p_rhs.front_compare_mask ||
			front_write_mask != p_rhs.front_write_mask ||
			front_reference != p_rhs.front_reference ||
			back_fail != p_rhs.back_fail ||
			back_pass != p_rhs.back_pass ||
			back_depth_fail != p_rhs.back_depth_fail ||
			back_compare != p_rhs.back_compare ||
			back_compare_mask != p_rhs.back_compare_mask ||
			back_write_mask != p_rhs.back_write_mask ||
			back_reference != p_rhs.back_reference ||
			memcmp(blend_const_bits, p_rhs.blend_const_bits, sizeof(blend_const_bits)) != 0 ||
			blend_attachments.size() != p_rhs.blend_attachments.size() ||
			spec_constants.size() != p_rhs.spec_constants.size()) {
		return false;
	}
	for (uint32_t i = 0; i < color_format_count; ++i) {
		if (color_formats[i] != p_rhs.color_formats[i]) {
			return false;
		}
	}
	for (uint32_t i = 0; i < blend_attachments.size(); ++i) {
		if (!(blend_attachments[i] == p_rhs.blend_attachments[i])) {
			return false;
		}
	}
	for (uint32_t i = 0; i < spec_constants.size(); ++i) {
		if (!(spec_constants[i] == p_rhs.spec_constants[i])) {
			return false;
		}
	}
	return true;
}

uint64_t RenderingDeviceDriverMetal::RenderPipelineCacheKey::hash64() const {
	uint64_t h = 14695981039346656037ull;
	auto mix_u64 = [&h](uint64_t p_val) {
		h ^= p_val;
		h *= 1099511628211ull;
	};
	mix_u64(cached_hash);
	mix_u64(shader_id);
	mix_u64(vertex_format_id);
	mix_u64(frag_slot_remap_key);
	mix_u64((uint64_t(render_primitive) << 32) | uint64_t(dynamic_state));
	mix_u64((uint64_t(color_format_count) << 32) | (uint64_t(depth_format) << 16) | uint64_t(stencil_format));
	for (uint32_t i = 0; i < color_format_count; ++i) {
		mix_u64(color_formats[i]);
	}
	mix_u64((uint64_t(raster_flags) << 32) | (uint64_t(cull_mode) << 16) | uint64_t(front_face));
	mix_u64((uint64_t(depth_bias_constant_bits) << 32) | uint64_t(depth_bias_slope_bits));
	mix_u64((uint64_t(depth_bias_clamp_bits) << 32) | uint64_t(patch_control_points));
	mix_u64((uint64_t(sample_count) << 32) | uint64_t(msaa_flags));
	mix_u64((uint64_t(depth_stencil_flags) << 32) | uint64_t(depth_compare_op));
	if (depth_stencil_flags & 2u) {
		mix_u64((uint64_t(front_fail) << 32) | uint64_t(front_pass));
		mix_u64((uint64_t(front_depth_fail) << 32) | uint64_t(front_compare));
		mix_u64((uint64_t(front_compare_mask) << 32) | uint64_t(front_write_mask));
		mix_u64((uint64_t(front_reference) << 32) | uint64_t(back_fail));
		mix_u64((uint64_t(back_pass) << 32) | uint64_t(back_depth_fail));
		mix_u64((uint64_t(back_compare) << 32) | uint64_t(back_compare_mask));
		mix_u64((uint64_t(back_write_mask) << 32) | uint64_t(back_reference));
	}
	mix_u64((uint64_t(blend_const_bits[0]) << 32) | uint64_t(blend_const_bits[1]));
	mix_u64((uint64_t(blend_const_bits[2]) << 32) | uint64_t(blend_const_bits[3]));
	for (const RenderPipelineBlendAttachmentKey &bk : blend_attachments) {
		const uint64_t lo = uint64_t(uint32_t(bk.slot)) |
				(uint64_t(bk.enable_blend) << 32) |
				(uint64_t(bk.src_color) << 40) |
				(uint64_t(bk.dst_color) << 48) |
				(uint64_t(bk.color_op) << 56);
		const uint64_t hi = uint64_t(bk.src_alpha) |
				(uint64_t(bk.dst_alpha) << 8) |
				(uint64_t(bk.alpha_op) << 16) |
				(uint64_t(bk.write_mask) << 24);
		mix_u64(lo);
		mix_u64(hi);
	}
	for (const PipelineSpecConstKey &sk : spec_constants) {
		mix_u64((uint64_t(sk.constant_id) << 32) | uint64_t(sk.type));
		mix_u64(sk.bits);
	}
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdull;
	h ^= h >> 33;
	return h;
}

bool RenderingDeviceDriverMetal::ComputePipelineCacheKey::operator==(const ComputePipelineCacheKey &p_rhs) const {
	if (cached_hash != p_rhs.cached_hash ||
			memcmp(library_key.data, p_rhs.library_key.data, sizeof(library_key.data)) != 0 ||
			uses_argument_buffers != p_rhs.uses_argument_buffers ||
			argument_buffer_count != p_rhs.argument_buffer_count ||
			dynamic_buffer_mask != p_rhs.dynamic_buffer_mask ||
			spec_constants.size() != p_rhs.spec_constants.size()) {
		return false;
	}
	for (uint32_t i = 0; i < spec_constants.size(); ++i) {
		if (!(spec_constants[i] == p_rhs.spec_constants[i])) {
			return false;
		}
	}
	return true;
}

std::shared_ptr<MDLibrary> RenderingDeviceDriverMetal::_get_or_create_remapped_frag_library(MDRenderShader *p_shader, const uint32_t *p_out_slots, uint32_t p_out_count, const uint32_t *p_in_slots, uint32_t p_in_count) {
	if (!p_shader || !p_shader->frag) {
		return nullptr;
	}

	const bool check_in = p_shader->uses_framebuffer_fetch && p_in_slots != nullptr && p_in_count > 0;
	bool is_identity = true;
	if (p_out_slots != nullptr) {
		for (uint32_t i = 0; i < p_out_count; i++) {
			if (p_out_slots[i] != UINT32_MAX && p_out_slots[i] != i) {
				is_identity = false;
				break;
			}
		}
	}
	if (is_identity && check_in) {
		for (uint32_t i = 0; i < p_in_count; i++) {
			if (p_in_slots[i] != UINT32_MAX && p_in_slots[i] != i) {
				is_identity = false;
				break;
			}
		}
	}
	if (is_identity) {
		return p_shader->frag;
	}

	uint64_t slot_key = 0;
	bool can_key_slots = p_out_count <= 8 && (!check_in || p_in_count <= 8);
	if (can_key_slots) {
		uint32_t out_packed = 0xFFFFFFFFu;
		if (p_out_slots != nullptr) {
			for (uint32_t i = 0; i < p_out_count; i++) {
				const uint32_t v = p_out_slots[i];
				if (v != UINT32_MAX && v >= 15u) {
					can_key_slots = false;
					break;
				}
				const uint32_t nib = (v == UINT32_MAX) ? 0xFu : (v & 0xFu);
				out_packed = (out_packed & ~(0xFu << (i * 4u))) | (nib << (i * 4u));
			}
		}
		uint32_t in_packed = 0xFFFFFFFFu;
		if (can_key_slots && check_in) {
			for (uint32_t i = 0; i < p_in_count; i++) {
				const uint32_t v = p_in_slots[i];
				if (v != UINT32_MAX && v >= 15u) {
					can_key_slots = false;
					break;
				}
				const uint32_t nib = (v == UINT32_MAX) ? 0xFu : (v & 0xFu);
				in_packed = (in_packed & ~(0xFu << (i * 4u))) | (nib << (i * 4u));
			}
		}
		slot_key = (uint64_t(in_packed) << 32u) | uint64_t(out_packed);
	}

	if (can_key_slots) {
		MutexLock shader_lock(p_shader->remapped_frag_mutex);
		for (const MDRenderShader::RemappedFragCacheItem &item : p_shader->remapped_frag_slot_cache) {
			if (item.slot_key == slot_key) {
				return item.lib;
			}
		}
	}

	PackedByteArray local_frag_code;
	uint32_t local_frag_compression_flags = 0;
	uint32_t local_frag_decompressed_size = 0;
	uint32_t local_frag_source_size = 0;
	{
		MutexLock shader_lock(p_shader->remapped_frag_mutex);
		local_frag_code = p_shader->frag_compressed_code;
		local_frag_compression_flags = p_shader->frag_code_compression_flags;
		local_frag_decompressed_size = p_shader->frag_code_decompressed_size;
		local_frag_source_size = p_shader->frag_source_size;
	}
	if (local_frag_source_size == 0 || local_frag_code.is_empty()) {
		return p_shader->frag;
	}

	Vector<uint8_t> decompressed_code;
	const uint8_t *src_bytes = nullptr;
	if (local_frag_decompressed_size > 0) {
		decompressed_code.resize(local_frag_decompressed_size);
		Ref<RenderingShaderContainer> container = shader_container_format->create_container();
		if (!container->decompress_code(local_frag_code.ptr(), local_frag_code.size(), local_frag_compression_flags, decompressed_code.ptrw(), decompressed_code.size())) {
			ERR_PRINT(vformat("Failed to decompress fragment shader '%s' for subpass slot remap.", String::utf8(p_shader->name.get_data())));
			return p_shader->frag;
		}
		src_bytes = decompressed_code.ptr();
	} else {
		src_bytes = local_frag_code.ptr();
	}

	const uint32_t avail_len = local_frag_decompressed_size > 0 ? local_frag_decompressed_size : (uint32_t)local_frag_code.size();
	if (local_frag_source_size > avail_len) {
		return p_shader->frag;
	}

	std::string src(reinterpret_cast<const char *>(src_bytes), local_frag_source_size);
	const size_t nul_pos = src.find('\0');
	if (nul_pos != std::string::npos) {
		src.resize(nul_pos);
	}
	if (src.empty()) {
		return p_shader->frag;
	}

	// SPIRV-Cross puts color outputs in a struct before main0 and framebuffer
	// fetch inputs in its parameters. Stage attributes can precede "fragment".
	size_t frag_pos = src.find(" main0(");
	if (frag_pos == std::string::npos) {
		frag_pos = src.size();
	}

	auto remap_section = [](const std::string &p_str, size_t p_begin, size_t p_end, const uint32_t *p_slots, uint32_t p_count) -> std::string {
		if (!p_slots || p_count == 0 || p_begin >= p_end) {
			return p_str.substr(p_begin, p_end - p_begin);
		}
		std::string out;
		out.reserve(p_end - p_begin + 16);
		static constexpr const char *kTag = "[[color(";
		static constexpr size_t kTagLen = 8;
		size_t cur = p_begin;
		while (cur < p_end) {
			size_t hit = p_str.find(kTag, cur);
			if (hit == std::string::npos || hit >= p_end) {
				out.append(p_str, cur, p_end - cur);
				break;
			}
			out.append(p_str, cur, hit + kTagLen - cur);
			size_t num_start = hit + kTagLen;
			size_t num_end = num_start;
			uint32_t val = 0;
			while (num_end < p_end && p_str[num_end] >= '0' && p_str[num_end] <= '9') {
				val = val * 10u + uint32_t(p_str[num_end] - '0');
				num_end++;
			}
			if (num_end > num_start && num_end + 1 < p_end && p_str[num_end] == ')' &&
					(p_str[num_end + 1] == ']' || p_str[num_end + 1] == ',')) {
				uint32_t mapped = (val < p_count && p_slots[val] != UINT32_MAX) ? p_slots[val] : val;
				out.append(std::to_string(mapped));
			} else {
				out.append(p_str, num_start, num_end - num_start);
			}
			cur = num_end;
		}
		return out;
	};

	std::string remapped = remap_section(src, 0, frag_pos, p_out_slots, p_out_count);
	if (check_in && frag_pos < src.size()) {
		remapped += remap_section(src, frag_pos, src.size(), p_in_slots, p_in_count);
	} else if (frag_pos < src.size()) {
		remapped.append(src, frag_pos, src.size() - frag_pos);
	}

	if (remapped == src) {
		if (can_key_slots) {
			MutexLock shader_lock(p_shader->remapped_frag_mutex);
			p_shader->remapped_frag_slot_cache.push_back({ slot_key, p_shader->frag });
		}
		return p_shader->frag;
	}

	std::string remapped_key_bytes = remapped;
	remapped_key_bytes.push_back(p_shader->frag_disable_fast_math ? '\x01' : '\x00');
	SHA256Digest remapped_hash(remapped_key_bytes.data(), remapped_key_bytes.size());
	MutexLock shader_lock(p_shader->remapped_frag_mutex);
	if (can_key_slots) {
		for (const MDRenderShader::RemappedFragCacheItem &item : p_shader->remapped_frag_slot_cache) {
			if (item.slot_key == slot_key) {
				return item.lib;
			}
		}
	}
	if (std::optional<std::shared_ptr<MDLibrary>> cached = shader_cache_get_library(remapped_hash); cached) {
		bool already_held = false;
		for (const std::shared_ptr<MDLibrary> &held : p_shader->remapped_frag_libs) {
			if (held.get() == cached->get()) {
				already_held = true;
				break;
			}
		}
		if (!already_held) {
			p_shader->remapped_frag_libs.push_back(*cached);
		}
		if (can_key_slots) {
			p_shader->remapped_frag_slot_cache.push_back({ slot_key, *cached });
		}
		return *cached;
	}

	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	const uint32_t msl_ver = p_shader->msl_version ? p_shader->msl_version : device_properties->features.msl_target_version;
	NS::SharedPtr<MTL::CompileOptions> options = make_shader_compile_options(msl_ver, p_shader->needs_debug_logging, p_shader->frag_is_position_invariant, p_shader->frag_disable_fast_math);

	ShaderCacheEntry *cd = memnew(ShaderCacheEntry(*this, remapped_hash));
	cd->name = p_shader->name;
	cd->stage = RDD::ShaderStage::SHADER_STAGE_FRAGMENT;
	NS::SharedPtr<NS::String> remapped_ns = NS::TransferPtr(NS::String::alloc()->init((void *)remapped.data(), remapped.size(), NS::UTF8StringEncoding));
	std::shared_ptr<MDLibrary> library = MDLibrary::create(cd, device, remapped_ns.get(), options.get(), _shader_load_strategy);
	shader_cache_set_entry(remapped_hash, cd);
	p_shader->remapped_frag_libs.push_back(library);
	if (can_key_slots) {
		p_shader->remapped_frag_slot_cache.push_back({ slot_key, library });
	}
	return library;
}

RDD::PipelineID RenderingDeviceDriverMetal::render_pipeline_create(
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
#ifdef __APPLE__
	AppleColdPsoReliefGuard apple_cold_pso_relief_guard(this);
#endif
	NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDRenderShader *shader = (MDRenderShader *)(p_shader.id);
	MTL::VertexDescriptor *vert_desc = reinterpret_cast<MTL::VertexDescriptor *>(p_vertex_format.id);
	MDRenderPass *pass = (MDRenderPass *)(p_render_pass.id);

	const MDSubpass &subpass = pass->subpasses[p_render_subpass];
	uint32_t out_slot_remap[MAX_COLOR_ATTACHMENT_COUNT];
	uint32_t in_slot_remap[MAX_COLOR_ATTACHMENT_COUNT];
	for (uint32_t k = 0; k < MAX_COLOR_ATTACHMENT_COUNT; k++) {
		out_slot_remap[k] = UINT32_MAX;
		in_slot_remap[k] = UINT32_MAX;
	}
	const uint32_t out_slot_count = MIN((uint32_t)subpass.color_references.size(), (uint32_t)MAX_COLOR_ATTACHMENT_COUNT);
	const uint32_t in_slot_count = MIN((uint32_t)subpass.input_references.size(), (uint32_t)MAX_COLOR_ATTACHMENT_COUNT);
	bool needs_frag_slot_remap = false;
	const bool subpass_has_ds = subpass.depth_stencil_reference.attachment != AttachmentReference::UNUSED;

	if (pass->is_tile_fused) {
		for (uint32_t i = 0; i < out_slot_count; i++) {
			uint32_t attachment = subpass.color_references[i].attachment;
			if (attachment != AttachmentReference::UNUSED) {
				const uint32_t slot = pass->attachments[attachment].metal_color_slot;
				out_slot_remap[i] = slot;
				if (slot != i) {
					needs_frag_slot_remap = true;
				}
			}
		}
		if (shader->uses_framebuffer_fetch) {
			for (uint32_t i = 0; i < in_slot_count; i++) {
				uint32_t attachment = subpass.input_references[i].attachment;
				if (attachment != AttachmentReference::UNUSED) {
					const uint32_t slot = pass->attachments[attachment].metal_color_slot;
					in_slot_remap[i] = slot;
					if (slot != i) {
						needs_frag_slot_remap = true;
					}
				}
			}
		}
	} else {
		if (shader->uses_framebuffer_fetch && in_slot_count > 0) {
			WARN_PRINT_ONCE(vformat("Metal: shader '%s' uses framebuffer fetch in subpass %d of a non-tile-fused render pass (%d attachments, %d subpass colors, %d inputs). Apple Tile Imageblock fusion was disabled (e.g. >%d distinct incompatible color slots); input attachment reads may fail validation.",
					shader->name.get_data(), p_render_subpass, pass->attachments.size(), out_slot_count, in_slot_count, MAX_COLOR_ATTACHMENT_COUNT));
		}
		for (uint32_t i = 0; i < out_slot_count; i++) {
			if (subpass.color_references[i].attachment != AttachmentReference::UNUSED) {
				out_slot_remap[i] = i;
			}
		}
	}

	uint64_t frag_slot_remap_key = 0;
	if (pass->is_tile_fused) {
		uint32_t out_packed = 0xFFFFFFFFu;
		for (uint32_t i = 0; i < out_slot_count; i++) {
			const uint32_t nib = (out_slot_remap[i] == UINT32_MAX) ? 0xFu : (out_slot_remap[i] & 0xFu);
			out_packed = (out_packed & ~(0xFu << (i * 4u))) | (nib << (i * 4u));
		}
		uint32_t in_packed = 0xFFFFFFFFu;
		if (shader->uses_framebuffer_fetch) {
			for (uint32_t i = 0; i < in_slot_count; i++) {
				const uint32_t nib = (in_slot_remap[i] == UINT32_MAX) ? 0xFu : (in_slot_remap[i] & 0xFu);
				in_packed = (in_packed & ~(0xFu << (i * 4u))) | (nib << (i * 4u));
			}
		}
		frag_slot_remap_key = (uint64_t(in_packed) << 32u) | uint64_t(out_packed);
	}

	// Build immutable cache key from all pipeline-defining inputs so repeated
	// render_pipeline_create calls reuse compiled Metal PSO + DepthStencilState.
	RenderPipelineCacheKey cache_key;
	cache_key.shader_id = p_shader.id;
	cache_key.vertex_format_id = p_vertex_format.id;
	cache_key.frag_slot_remap_key = frag_slot_remap_key;
	cache_key.render_primitive = uint32_t(p_render_primitive);
	cache_key.dynamic_state = uint32_t(p_dynamic_state);
	if (pass->is_tile_fused) {
		cache_key.color_format_count = MIN<uint32_t>(pass->fused_color_count, MAX_COLOR_ATTACHMENT_COUNT);
		for (const MDAttachment &att : pass->attachments) {
			if ((att.type & MDAttachmentType::Color) && att.metal_color_slot < MAX_COLOR_ATTACHMENT_COUNT) {
				cache_key.color_formats[att.metal_color_slot] = uint16_t(att.format);
			}
		}
		if (pass->fused_depth_stencil_attachment != AttachmentReference::UNUSED) {
			const MDAttachment &a = pass->attachments[pass->fused_depth_stencil_attachment];
			if (a.type & MDAttachmentType::Depth) {
				cache_key.depth_format = uint16_t(a.format);
			}
			if (a.type & MDAttachmentType::Stencil) {
				cache_key.stencil_format = uint16_t(a.format);
			}
		}
	} else {
		cache_key.color_format_count = out_slot_count;
		for (uint32_t i = 0; i < cache_key.color_format_count; ++i) {
			const uint32_t attachment = subpass.color_references[i].attachment;
			if (attachment != AttachmentReference::UNUSED) {
				cache_key.color_formats[i] = uint16_t(pass->attachments[attachment].format);
			}
		}
		if (subpass_has_ds) {
			const MDAttachment &a = pass->attachments[subpass.depth_stencil_reference.attachment];
			if (a.type & MDAttachmentType::Depth) {
				cache_key.depth_format = uint16_t(a.format);
			}
			if (a.type & MDAttachmentType::Stencil) {
				cache_key.stencil_format = uint16_t(a.format);
			}
		}
	}
	cache_key.raster_flags =
			(p_rasterization_state.discard_primitives ? 1u : 0u) |
			(p_rasterization_state.enable_depth_clamp ? 2u : 0u) |
			(p_rasterization_state.wireframe ? 4u : 0u) |
			(p_rasterization_state.depth_bias_enabled ? 8u : 0u);
	cache_key.cull_mode = uint32_t(p_rasterization_state.cull_mode);
	cache_key.front_face = uint32_t(p_rasterization_state.front_face);
	cache_key.depth_bias_constant_bits = _metal_float_bits(p_rasterization_state.depth_bias_constant_factor);
	cache_key.depth_bias_slope_bits = _metal_float_bits(p_rasterization_state.depth_bias_slope_factor);
	cache_key.depth_bias_clamp_bits = _metal_float_bits(p_rasterization_state.depth_bias_clamp);
	cache_key.patch_control_points = p_rasterization_state.patch_control_points;
	{
		SampleCount resolved_samples = SampleCount1;
		if (p_multisample_state.sample_count > TEXTURE_SAMPLES_1) {
			resolved_samples = (*device_properties).find_nearest_supported_sample_count(p_multisample_state.sample_count);
		}
		cache_key.sample_count = uint32_t(resolved_samples);
	}
	cache_key.msaa_flags =
			(p_multisample_state.enable_alpha_to_coverage ? 1u : 0u) |
			(p_multisample_state.enable_alpha_to_one ? 2u : 0u);
	{
		const bool key_depth_enabled = subpass_has_ds && p_depth_stencil_state.enable_depth_test && cache_key.depth_format != uint16_t(MTL::PixelFormatInvalid);
		const bool key_stencil_enabled = subpass_has_ds && p_depth_stencil_state.enable_stencil && cache_key.stencil_format != uint16_t(MTL::PixelFormatInvalid);
		cache_key.depth_stencil_flags =
				(key_depth_enabled ? 1u : 0u) |
				(key_stencil_enabled ? 2u : 0u) |
				(p_depth_stencil_state.enable_depth_write ? 4u : 0u);
		if (key_depth_enabled || key_stencil_enabled) {
			cache_key.depth_compare_op = uint32_t(p_depth_stencil_state.depth_compare_operator);
		}
		if (key_stencil_enabled) {
			cache_key.front_fail = uint32_t(p_depth_stencil_state.front_op.fail);
			cache_key.front_pass = uint32_t(p_depth_stencil_state.front_op.pass);
			cache_key.front_depth_fail = uint32_t(p_depth_stencil_state.front_op.depth_fail);
			cache_key.front_compare = uint32_t(p_depth_stencil_state.front_op.compare);
			cache_key.front_compare_mask = p_depth_stencil_state.front_op.compare_mask;
			cache_key.front_write_mask = p_depth_stencil_state.front_op.write_mask;
			cache_key.front_reference = p_depth_stencil_state.front_op.reference;
			cache_key.back_fail = uint32_t(p_depth_stencil_state.back_op.fail);
			cache_key.back_pass = uint32_t(p_depth_stencil_state.back_op.pass);
			cache_key.back_depth_fail = uint32_t(p_depth_stencil_state.back_op.depth_fail);
			cache_key.back_compare = uint32_t(p_depth_stencil_state.back_op.compare);
			cache_key.back_compare_mask = p_depth_stencil_state.back_op.compare_mask;
			cache_key.back_write_mask = p_depth_stencil_state.back_op.write_mask;
			cache_key.back_reference = p_depth_stencil_state.back_op.reference;
		}
	}
	cache_key.blend_const_bits[0] = _metal_float_bits(p_blend_state.blend_constant.r);
	cache_key.blend_const_bits[1] = _metal_float_bits(p_blend_state.blend_constant.g);
	cache_key.blend_const_bits[2] = _metal_float_bits(p_blend_state.blend_constant.b);
	cache_key.blend_const_bits[3] = _metal_float_bits(p_blend_state.blend_constant.a);
	cache_key.blend_attachments.reserve(p_color_attachments.size());
	for (uint32_t i = 0; i < p_color_attachments.size(); ++i) {
		if (p_color_attachments[i] == ATTACHMENT_UNUSED || i >= MAX_COLOR_ATTACHMENT_COUNT) {
			continue;
		}
		const uint32_t target_slot = out_slot_remap[i];
		if (target_slot == UINT32_MAX) {
			continue;
		}
		const PipelineColorBlendState::Attachment &bs = p_blend_state.attachments[i];
		RenderPipelineBlendAttachmentKey bk;
		bk.slot = int32_t(target_slot);
		bk.enable_blend = bs.enable_blend ? 1u : 0u;
		bk.src_color = uint8_t(bs.src_color_blend_factor);
		bk.dst_color = uint8_t(bs.dst_color_blend_factor);
		bk.color_op = uint8_t(bs.color_blend_op);
		bk.src_alpha = uint8_t(bs.src_alpha_blend_factor);
		bk.dst_alpha = uint8_t(bs.dst_alpha_blend_factor);
		bk.alpha_op = uint8_t(bs.alpha_blend_op);
		bk.write_mask = (bs.write_r ? 1u : 0u) | (bs.write_g ? 2u : 0u) | (bs.write_b ? 4u : 0u) | (bs.write_a ? 8u : 0u);
		cache_key.blend_attachments.push_back(bk);
	}
	cache_key.spec_constants.reserve(p_specialization_constants.size());
	for (uint32_t i = 0; i < p_specialization_constants.size(); ++i) {
		PipelineSpecConstKey sk;
		sk.constant_id = p_specialization_constants[i].constant_id;
		sk.type = uint32_t(p_specialization_constants[i].type);
		sk.bits = _metal_spec_const_bits(p_specialization_constants[i]);
		cache_key.spec_constants.push_back(sk);
	}
	{
		uint32_t h = hash_murmur3_one_64(cache_key.shader_id);
		h = hash_murmur3_one_64(cache_key.vertex_format_id, h);
		h = hash_murmur3_one_64(cache_key.frag_slot_remap_key, h);
		h = hash_murmur3_one_32(cache_key.render_primitive, h);
		h = hash_murmur3_one_32(cache_key.dynamic_state, h);
		h = hash_murmur3_one_32(cache_key.color_format_count, h);
		if (cache_key.color_format_count > 0) {
			h = hash_murmur3_buffer(cache_key.color_formats, cache_key.color_format_count * sizeof(cache_key.color_formats[0]), h);
		}
		h = hash_murmur3_one_32((uint32_t(cache_key.depth_format) << 16) | cache_key.stencil_format, h);
		h = hash_murmur3_one_32(cache_key.raster_flags, h);
		h = hash_murmur3_one_32((cache_key.cull_mode << 8) | cache_key.front_face, h);
		h = hash_murmur3_one_32(cache_key.depth_bias_constant_bits, h);
		h = hash_murmur3_one_32(cache_key.depth_bias_slope_bits, h);
		h = hash_murmur3_one_32(cache_key.depth_bias_clamp_bits, h);
		h = hash_murmur3_one_32(cache_key.patch_control_points, h);
		h = hash_murmur3_one_32(cache_key.sample_count, h);
		h = hash_murmur3_one_32(cache_key.msaa_flags, h);
		h = hash_murmur3_one_32(cache_key.depth_stencil_flags, h);
		h = hash_murmur3_one_32(cache_key.depth_compare_op, h);
		if (cache_key.depth_stencil_flags & 2u) {
			h = hash_murmur3_one_32(cache_key.front_fail, h);
			h = hash_murmur3_one_32(cache_key.front_pass, h);
			h = hash_murmur3_one_32(cache_key.front_depth_fail, h);
			h = hash_murmur3_one_32(cache_key.front_compare, h);
			h = hash_murmur3_one_32(cache_key.front_compare_mask, h);
			h = hash_murmur3_one_32(cache_key.front_write_mask, h);
			h = hash_murmur3_one_32(cache_key.front_reference, h);
			h = hash_murmur3_one_32(cache_key.back_fail, h);
			h = hash_murmur3_one_32(cache_key.back_pass, h);
			h = hash_murmur3_one_32(cache_key.back_depth_fail, h);
			h = hash_murmur3_one_32(cache_key.back_compare, h);
			h = hash_murmur3_one_32(cache_key.back_compare_mask, h);
			h = hash_murmur3_one_32(cache_key.back_write_mask, h);
			h = hash_murmur3_one_32(cache_key.back_reference, h);
		}
		h = hash_murmur3_buffer(cache_key.blend_const_bits, sizeof(cache_key.blend_const_bits), h);
		for (const RenderPipelineBlendAttachmentKey &bk : cache_key.blend_attachments) {
			h = hash_murmur3_one_32(uint32_t(bk.slot), h);
			h = hash_murmur3_one_32(uint32_t(bk.enable_blend) | (uint32_t(bk.src_color) << 8) | (uint32_t(bk.dst_color) << 16) | (uint32_t(bk.color_op) << 24), h);
			h = hash_murmur3_one_32(uint32_t(bk.src_alpha) | (uint32_t(bk.dst_alpha) << 8) | (uint32_t(bk.alpha_op) << 16) | (uint32_t(bk.write_mask) << 24), h);
		}
		for (const PipelineSpecConstKey &sk : cache_key.spec_constants) {
			h = hash_murmur3_one_32(sk.constant_id, h);
			h = hash_murmur3_one_32(sk.type, h);
			h = hash_murmur3_one_32(sk.bits, h);
		}
		cache_key.cached_hash = hash_fmix32(h);
	}
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (RenderPipelineCacheEntry *cached = render_pso_cache.getptr(cache_key)) {
			cached->last_used_tick = ++render_pso_cache_lru_clock;
			shader->has_cached_pso.store(true, std::memory_order_release);
			MDRenderPipeline *pipeline = new MDRenderPipeline();
			pipeline->state = cached->state;
			pipeline->depth_stencil = cached->depth_stencil;
			pipeline->sample_count = cached->sample_count;
			pipeline->raster_state = cached->raster_state;
			pipeline->shader = shader;
			render_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			total_render_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			return PipelineID(pipeline);
		}
		if (!archive_fail_on_miss && failed_render_pso_keys.has(cache_key)) {
			failed_render_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			return PipelineID();
		}
	}

	os_signpost_id_t reflect_id = os_signpost_id_make_with_pointer(LOG_INTERVALS, shader);
	os_signpost_interval_begin(LOG_INTERVALS, reflect_id, "render_pipeline_create", "shader_name=%{public}s", shader->name.get_data());
	DEFER([=]() {
		os_signpost_interval_end(LOG_INTERVALS, reflect_id, "render_pipeline_create");
	});

	os_signpost_event_emit(LOG_DRIVER, OS_SIGNPOST_ID_EXCLUSIVE, "create_pipeline");

	NS::SharedPtr<MTL::RenderPipelineDescriptor> desc = NS::TransferPtr(MTL::RenderPipelineDescriptor::alloc()->init());

	if (pass->is_tile_fused) {
		for (const MDAttachment &att : pass->attachments) {
			if ((att.type & MDAttachmentType::Color) && att.metal_color_slot != UINT32_MAX) {
				MTL::RenderPipelineColorAttachmentDescriptor *ca_desc = desc->colorAttachments()->object(att.metal_color_slot);
				ca_desc->setPixelFormat(att.format);
				ca_desc->setBlendingEnabled(false);
				ca_desc->setWriteMask(MTL::ColorWriteMaskNone);
			}
		}
		if (pass->fused_depth_stencil_attachment != AttachmentReference::UNUSED) {
			const MDAttachment &a = pass->attachments[pass->fused_depth_stencil_attachment];
			if (a.type & MDAttachmentType::Depth) {
				desc->setDepthAttachmentPixelFormat(a.format);
			}
			if (a.type & MDAttachmentType::Stencil) {
				desc->setStencilAttachmentPixelFormat(a.format);
			}
		}
	} else {
		for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
			uint32_t attachment = subpass.color_references[i].attachment;
			if (attachment != AttachmentReference::UNUSED) {
				const MDAttachment &a = pass->attachments[attachment];
				desc->colorAttachments()->object(i)->setPixelFormat(a.format);
				if (i < MAX_COLOR_ATTACHMENT_COUNT) {
					out_slot_remap[i] = i;
				}
			} else if (i < MAX_COLOR_ATTACHMENT_COUNT) {
				desc->colorAttachments()->object(i)->setWriteMask(MTL::ColorWriteMaskNone);
			}
		}

		if (subpass_has_ds) {
			uint32_t attachment = subpass.depth_stencil_reference.attachment;
			const MDAttachment &a = pass->attachments[attachment];

			if (a.type & MDAttachmentType::Depth) {
				desc->setDepthAttachmentPixelFormat(a.format);
			}

			if (a.type & MDAttachmentType::Stencil) {
				desc->setStencilAttachmentPixelFormat(a.format);
			}
		}
	}

	desc->setVertexDescriptor(vert_desc);
	if (_enable_debug_labels) {
		desc->setLabel(conv::to_nsstring(shader->name));
	}

	if (shader->uses_argument_buffers) {
		// Set mutability of argument buffers.
		for (uint32_t i = 0; i < shader->sets.size(); i++) {
			const UniformSet &set = shader->sets[i];
			const MTL::Mutability mutability = set.dynamic_uniforms.is_empty() ? MTL::MutabilityImmutable : MTL::MutabilityMutable;
			desc->vertexBuffers()->object(i)->setMutability(mutability);
			desc->fragmentBuffers()->object(i)->setMutability(mutability);
		}
	}

	// Input assembly & tessellation.

	std::unique_ptr<MDRenderPipeline> pipeline = std::make_unique<MDRenderPipeline>();

	switch (p_render_primitive) {
		case RENDER_PRIMITIVE_POINTS:
			desc->setInputPrimitiveTopology(MTL::PrimitiveTopologyClassPoint);
			break;
		case RENDER_PRIMITIVE_LINES:
		case RENDER_PRIMITIVE_LINES_WITH_ADJACENCY:
		case RENDER_PRIMITIVE_LINESTRIPS_WITH_ADJACENCY:
		case RENDER_PRIMITIVE_LINESTRIPS:
			desc->setInputPrimitiveTopology(MTL::PrimitiveTopologyClassLine);
			break;
		case RENDER_PRIMITIVE_TRIANGLES:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS:
		case RENDER_PRIMITIVE_TRIANGLES_WITH_ADJACENCY:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_AJACENCY:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			desc->setInputPrimitiveTopology(MTL::PrimitiveTopologyClassTriangle);
			break;
		case RENDER_PRIMITIVE_TESSELATION_PATCH:
			desc->setMaxTessellationFactor(p_rasterization_state.patch_control_points);
			desc->setTessellationPartitionMode(MTL::TessellationPartitionModeInteger);
			ERR_FAIL_V_MSG(PipelineID(), "tessellation not implemented");
			break;
		case RENDER_PRIMITIVE_MAX:
		default:
			desc->setInputPrimitiveTopology(MTL::PrimitiveTopologyClassUnspecified);
			break;
	}

	switch (p_render_primitive) {
		case RENDER_PRIMITIVE_POINTS:
			pipeline->raster_state.render_primitive = MTL::PrimitiveTypePoint;
			break;
		case RENDER_PRIMITIVE_LINES:
		case RENDER_PRIMITIVE_LINES_WITH_ADJACENCY:
			pipeline->raster_state.render_primitive = MTL::PrimitiveTypeLine;
			break;
		case RENDER_PRIMITIVE_LINESTRIPS:
		case RENDER_PRIMITIVE_LINESTRIPS_WITH_ADJACENCY:
			pipeline->raster_state.render_primitive = MTL::PrimitiveTypeLineStrip;
			break;
		case RENDER_PRIMITIVE_TRIANGLES:
		case RENDER_PRIMITIVE_TRIANGLES_WITH_ADJACENCY:
			pipeline->raster_state.render_primitive = MTL::PrimitiveTypeTriangle;
			break;
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_AJACENCY:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			pipeline->raster_state.render_primitive = MTL::PrimitiveTypeTriangleStrip;
			break;
		default:
			break;
	}

	// Rasterization.
	desc->setRasterizationEnabled(!p_rasterization_state.discard_primitives);
	pipeline->raster_state.clip_mode = p_rasterization_state.enable_depth_clamp ? MTL::DepthClipModeClamp : MTL::DepthClipModeClip;
	pipeline->raster_state.fill_mode = p_rasterization_state.wireframe ? MTL::TriangleFillModeLines : MTL::TriangleFillModeFill;

	static const MTL::CullMode CULL_MODE[3] = {
		MTL::CullModeNone,
		MTL::CullModeFront,
		MTL::CullModeBack,
	};
	pipeline->raster_state.cull_mode = CULL_MODE[p_rasterization_state.cull_mode];
	pipeline->raster_state.winding = (p_rasterization_state.front_face == POLYGON_FRONT_FACE_CLOCKWISE) ? MTL::WindingClockwise : MTL::WindingCounterClockwise;
	pipeline->raster_state.depth_bias.enabled = p_rasterization_state.depth_bias_enabled;
	pipeline->raster_state.depth_bias.depth_bias = p_rasterization_state.depth_bias_constant_factor;
	pipeline->raster_state.depth_bias.slope_scale = p_rasterization_state.depth_bias_slope_factor;
	pipeline->raster_state.depth_bias.clamp = p_rasterization_state.depth_bias_clamp;
	// In Metal there is no line width.
	if (!Math::is_equal_approx(p_rasterization_state.line_width, 1.0f)) {
		WARN_PRINT("unsupported: line width");
	}

	// Multisample.
	if (p_multisample_state.enable_sample_shading) {
		WARN_PRINT("unsupported: multi-sample shading");
	}

	if (p_multisample_state.sample_count > TEXTURE_SAMPLES_1) {
		pipeline->sample_count = (*device_properties).find_nearest_supported_sample_count(p_multisample_state.sample_count);
	}
	desc->setRasterSampleCount(static_cast<NS::UInteger>(pipeline->sample_count));
	desc->setAlphaToCoverageEnabled(p_multisample_state.enable_alpha_to_coverage);
	desc->setAlphaToOneEnabled(p_multisample_state.enable_alpha_to_one);

	// Depth buffer.
	bool depth_enabled = subpass_has_ds && p_depth_stencil_state.enable_depth_test && desc->depthAttachmentPixelFormat() != MTL::PixelFormatInvalid;
	bool stencil_enabled = subpass_has_ds && p_depth_stencil_state.enable_stencil && desc->stencilAttachmentPixelFormat() != MTL::PixelFormatInvalid;

	if (depth_enabled || stencil_enabled) {
		NS::SharedPtr<MTL::DepthStencilDescriptor> ds_desc = NS::TransferPtr(MTL::DepthStencilDescriptor::alloc()->init());

		pipeline->raster_state.depth_test.enabled = depth_enabled;
		ds_desc->setDepthWriteEnabled(depth_enabled && p_depth_stencil_state.enable_depth_write);
		ds_desc->setDepthCompareFunction(depth_enabled ? COMPARE_OPERATORS[p_depth_stencil_state.depth_compare_operator] : MTL::CompareFunctionAlways);
		if (p_depth_stencil_state.enable_depth_range) {
			WARN_PRINT("unsupported: depth range");
		}

		if (stencil_enabled) {
			pipeline->raster_state.stencil.enabled = true;
			pipeline->raster_state.stencil.front_reference = p_depth_stencil_state.front_op.reference;
			pipeline->raster_state.stencil.back_reference = p_depth_stencil_state.back_op.reference;

			{
				// Front.
				NS::SharedPtr<MTL::StencilDescriptor> sd = NS::TransferPtr(MTL::StencilDescriptor::alloc()->init());
				sd->setStencilFailureOperation(STENCIL_OPERATIONS[p_depth_stencil_state.front_op.fail]);
				sd->setDepthStencilPassOperation(STENCIL_OPERATIONS[p_depth_stencil_state.front_op.pass]);
				sd->setDepthFailureOperation(STENCIL_OPERATIONS[p_depth_stencil_state.front_op.depth_fail]);
				sd->setStencilCompareFunction(COMPARE_OPERATORS[p_depth_stencil_state.front_op.compare]);
				sd->setReadMask(p_depth_stencil_state.front_op.compare_mask);
				sd->setWriteMask(p_depth_stencil_state.front_op.write_mask);
				ds_desc->setFrontFaceStencil(sd.get());
			}
			{
				// Back.
				NS::SharedPtr<MTL::StencilDescriptor> sd = NS::TransferPtr(MTL::StencilDescriptor::alloc()->init());
				sd->setStencilFailureOperation(STENCIL_OPERATIONS[p_depth_stencil_state.back_op.fail]);
				sd->setDepthStencilPassOperation(STENCIL_OPERATIONS[p_depth_stencil_state.back_op.pass]);
				sd->setDepthFailureOperation(STENCIL_OPERATIONS[p_depth_stencil_state.back_op.depth_fail]);
				sd->setStencilCompareFunction(COMPARE_OPERATORS[p_depth_stencil_state.back_op.compare]);
				sd->setReadMask(p_depth_stencil_state.back_op.compare_mask);
				sd->setWriteMask(p_depth_stencil_state.back_op.write_mask);
				ds_desc->setBackFaceStencil(sd.get());
			}
		}

		pipeline->depth_stencil = NS::TransferPtr(device->newDepthStencilState(ds_desc.get()));
		ERR_FAIL_COND_V_MSG(!pipeline->depth_stencil, PipelineID(), "Failed to create depth stencil state");
	} else {
		// TODO(sgc): FB13671991 raised as Apple docs state calling setDepthStencilState:nil is valid, but currently generates an exception
		pipeline->depth_stencil = NS::RetainPtr(get_resource_cache().get_depth_stencil_state(false, false));
	}
	pipeline->raster_state.depth_stencil = pipeline->depth_stencil.get();

	// Blend state.
	uint32_t enabled_color_attachment_slots = 0;
	{
		for (uint32_t i = 0; i < p_color_attachments.size(); i++) {
			if (p_color_attachments[i] == ATTACHMENT_UNUSED) {
				if (!pass->is_tile_fused && i < MAX_COLOR_ATTACHMENT_COUNT) {
					desc->colorAttachments()->object(i)->setWriteMask(MTL::ColorWriteMaskNone);
				}
				continue;
			}
			if (i >= MAX_COLOR_ATTACHMENT_COUNT) {
				continue;
			}
			const uint32_t target_slot = out_slot_remap[i];
			if (target_slot == UINT32_MAX) {
				continue;
			}

			const PipelineColorBlendState::Attachment &bs = p_blend_state.attachments[i];

			MTL::RenderPipelineColorAttachmentDescriptor *ca_desc = desc->colorAttachments()->object(target_slot);
			ca_desc->setBlendingEnabled(bs.enable_blend);

			ca_desc->setSourceRGBBlendFactor(BLEND_FACTORS[bs.src_color_blend_factor]);
			ca_desc->setDestinationRGBBlendFactor(BLEND_FACTORS[bs.dst_color_blend_factor]);
			ca_desc->setRgbBlendOperation(BLEND_OPERATIONS[bs.color_blend_op]);

			ca_desc->setSourceAlphaBlendFactor(BLEND_FACTORS[bs.src_alpha_blend_factor]);
			ca_desc->setDestinationAlphaBlendFactor(BLEND_FACTORS[bs.dst_alpha_blend_factor]);
			ca_desc->setAlphaBlendOperation(BLEND_OPERATIONS[bs.alpha_blend_op]);

			MTL::ColorWriteMask writeMask = MTL::ColorWriteMaskNone;
			if (bs.write_r) {
				writeMask |= MTL::ColorWriteMaskRed;
			}
			if (bs.write_g) {
				writeMask |= MTL::ColorWriteMaskGreen;
			}
			if (bs.write_b) {
				writeMask |= MTL::ColorWriteMaskBlue;
			}
			if (bs.write_a) {
				writeMask |= MTL::ColorWriteMaskAlpha;
			}
			ca_desc->setWriteMask(writeMask);
			if (target_slot < MAX_COLOR_ATTACHMENT_COUNT) {
				enabled_color_attachment_slots |= (1u << target_slot);
			}
		}

		pipeline->raster_state.blend.r = p_blend_state.blend_constant.r;
		pipeline->raster_state.blend.g = p_blend_state.blend_constant.g;
		pipeline->raster_state.blend.b = p_blend_state.blend_constant.b;
		pipeline->raster_state.blend.a = p_blend_state.blend_constant.a;
	}

	// Inspect the actual configured color attachment slots on `desc` so
	// `has_color_attachment` and `writable_color_attachment_mask` match the exact
	// `desc->colorAttachments()->object(slot)->pixelFormat()` and write masks Metal compiles.
	bool has_color_attachment = false;
	uint32_t writable_color_attachment_mask = 0;
	for (uint32_t slot = 0; slot < MAX_COLOR_ATTACHMENT_COUNT; ++slot) {
		if ((enabled_color_attachment_slots & (1u << slot)) == 0) {
			continue;
		}
		MTL::RenderPipelineColorAttachmentDescriptor *ca_desc = desc->colorAttachments()->object(slot);
		if (ca_desc != nullptr &&
				ca_desc->pixelFormat() != MTL::PixelFormatInvalid &&
				ca_desc->writeMask() != MTL::ColorWriteMaskNone) {
			has_color_attachment = true;
			writable_color_attachment_mask |= (1u << slot);
		}
	}

	// Dynamic state.

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_DEPTH_BIAS)) {
		pipeline->raster_state.depth_bias.enabled = true;
	}

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_BLEND_CONSTANTS)) {
		pipeline->raster_state.blend.enabled = true;
	}

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_DEPTH_BOUNDS)) {
		// TODO(sgc): ??
	}

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_COMPARE_MASK)) {
		// TODO(sgc): ??
	}

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_WRITE_MASK)) {
		// TODO(sgc): ??
	}

	if (p_dynamic_state.has_flag(DYNAMIC_STATE_STENCIL_REFERENCE)) {
		pipeline->raster_state.stencil.enabled = true;
	}

	std::shared_ptr<MDLibrary> local_vert;
	std::shared_ptr<MDLibrary> local_frag;
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (shader->modules_destroyed) {
			ERR_FAIL_V_MSG(PipelineID(), "Render shader modules have already been destroyed.");
		}
		local_vert = shader->vert;
		local_frag = shader->frag;
	}

	if (local_vert) {
		Result<NS::SharedPtr<MTL::Function>> function_or_err = _create_function(local_vert.get(), MTLSTR("main0"), p_specialization_constants);
		if (std::holds_alternative<Error>(function_or_err)) {
			if (!archive_fail_on_miss) {
				_record_failed_render_pso(cache_key);
			}
			return PipelineID();
		}
		desc->setVertexFunction(std::get<NS::SharedPtr<MTL::Function>>(function_or_err).get());
	}

	if (local_frag) {
		if (needs_frag_slot_remap) {
			if (std::shared_ptr<MDLibrary> remapped_frag = _get_or_create_remapped_frag_library(shader, out_slot_remap, out_slot_count, in_slot_remap, in_slot_count)) {
				local_frag = std::move(remapped_frag);
			}
		}
		Result<NS::SharedPtr<MTL::Function>> function_or_err = _create_function(local_frag.get(), MTLSTR("main0"), p_specialization_constants);
		if (std::holds_alternative<Error>(function_or_err)) {
			if (!archive_fail_on_miss) {
				_record_failed_render_pso(cache_key);
			}
			return PipelineID();
		}
		desc->setFragmentFunction(std::get<NS::SharedPtr<MTL::Function>>(function_or_err).get());
	}

	NS::SharedPtr<MTL::BinaryArchive> local_archive = _acquire_pipeline_archive();
	NS::SharedPtr<MTL::BinaryArchive> local_archive_layers[MAX_READONLY_ARCHIVE_LAYERS];
	uint32_t local_archive_layer_count = 0;

	MTL::PipelineOption options = MTL::PipelineOptionNone;
	MTL::BinaryArchive *arc = local_archive.get();
	NS::Error *error = nullptr;
	bool arc_probed_hit = false;
	bool render_archive_reached_cap = false;
	if (arc && !needs_frag_slot_remap) {
		MutexLock lock(archive_mutex);
		if (archive.get() == arc) {
			local_archive_layer_count = archive_readonly_count;
			for (uint32_t li = 0; li < local_archive_layer_count; ++li) {
				local_archive_layers[li] = archive_readonly_layers[li];
			}
		}
	}
	if (arc && !needs_frag_slot_remap) {
		if (archive_fail_on_miss) {
			options |= MTL::PipelineOptionFailOnBinaryArchiveMiss;
		}
		// Shared lock allows concurrent newRenderPipelineState reads across threads;
		// exclusive lock guards addRenderPipelineFunctions & serializeToURL (BUG-189B).
		// On interactive frames (!archive_fail_on_miss), use try_to_lock so the render
		// thread never stalls 150-350ms behind a background serializeToURL() flush.
		{
			std::shared_lock<std::shared_mutex> read_lock(archive_serialize_mutex, std::defer_lock);
			const bool locked_arc = archive_fail_on_miss
					? (read_lock.lock(), true)
					: read_lock.try_lock();
			NS::Object *arc_objs[MAX_READONLY_ARCHIVE_LAYERS + 1];
			NS::UInteger arc_count = 0;
			for (uint32_t li = 0; li < local_archive_layer_count; ++li) {
				if (local_archive_layers[li]) {
					arc_objs[arc_count++] = local_archive_layers[li].get();
				}
			}
			if (locked_arc) {
				arc_objs[arc_count++] = arc;
			}
			if (arc_count > 0) {
				NS::SharedPtr<NS::Array> archives = NS::TransferPtr(NS::Array::array(arc_objs, arc_count)->retain());
				desc->setBinaryArchives(archives.get());
			}
			if (arc_count > 0 && !archive_fail_on_miss) {
				NS::Error *probe_err = nullptr;
				pipeline->state = NS::TransferPtr(device->newRenderPipelineState(desc.get(), MTL::PipelineOptionFailOnBinaryArchiveMiss, nullptr, &probe_err));
				if (probe_err == nullptr && pipeline->state) {
					arc_probed_hit = true;
				} else {
					pipeline->state.reset();
				}
			} else if (archive_fail_on_miss) {
				pipeline->state = NS::TransferPtr(device->newRenderPipelineState(desc.get(), options, nullptr, &error));
				arc_probed_hit = error == nullptr && pipeline->state;
			}
		}
		if (!pipeline->state && !archive_fail_on_miss) {
			desc->setBinaryArchives(nullptr);
#if defined(IOS_ENABLED)
			MutexLock ios_compile_lock(ios_pso_compile_mutex);
#endif
			pipeline->state = NS::TransferPtr(device->newRenderPipelineState(desc.get(), options, nullptr, &error));
		}
		const bool can_archive_render_pipeline =
				desc->vertexFunction() != nullptr &&
				desc->vertexFunction()->functionType() == MTL::FunctionTypeVertex &&
				desc->fragmentFunction() != nullptr &&
				desc->fragmentFunction()->functionType() == MTL::FunctionTypeFragment &&
				desc->isRasterizationEnabled() &&
				has_color_attachment &&
				shader->has_msl_fragment_color_output &&
				shader->fragment_output_mask != 0 &&
				(shader->fragment_output_mask & writable_color_attachment_mask) == shader->fragment_output_mask;
		if (error == nullptr && pipeline->state && !arc_probed_hit && can_archive_render_pipeline) {
			const uint64_t pipeline_key_hash = cache_key.hash64();
			if (_can_add_to_pipeline_archive(arc, false, pipeline_key_hash, true)) {
				std::unique_lock<std::shared_mutex> write_lock(archive_serialize_mutex, std::try_to_lock);
				if (write_lock.owns_lock() && _can_add_to_pipeline_archive(arc, false, pipeline_key_hash, true)) {
					// Clear binaryArchives after newRenderPipelineState() lookup so the descriptor
					// passed to addRenderPipelineFunctions() and stored for self-healing replay is clean.
					desc->setBinaryArchives(nullptr);
					NS::Error *arc_err = nullptr;
					if (arc->addRenderPipelineFunctions(desc.get(), &arc_err)) {
						NS::SharedPtr<MTL::RenderPipelineDescriptor> desc_copy = NS::TransferPtr(desc->copy());
						if (desc_copy) {
							desc_copy->setBinaryArchives(nullptr);
						}
						_record_pipeline_archive_addition(arc, false, pipeline_key_hash, std::move(desc_copy), shader->name);
						if (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) {
							MutexLock lock(archive_mutex);
							render_archive_reached_cap = (archive.get() == arc) && (archive_added_pipelines >= ARCHIVE_WARMUP_MAX_PIPELINES);
						}
					} else if (arc_err != nullptr) {
						print_verbose(String("Metal binary archive addRenderPipelineFunctions skipped: ") + arc_err->localizedDescription()->utf8String());
					}
				}
			}
		}
	} else {
		if (archive_fail_on_miss && !needs_frag_slot_remap) {
			ERR_FAIL_V_MSG(PipelineID(), "Missing Metal render pipeline archive.");
		}
#if defined(IOS_ENABLED)
		MutexLock ios_compile_lock(ios_pso_compile_mutex);
#endif
		pipeline->state = NS::TransferPtr(device->newRenderPipelineState(desc.get(), options, nullptr, &error));
	}
	pipeline->shader = shader;

	if (error != nullptr || !pipeline->state) {
		if (!archive_fail_on_miss) {
			_record_failed_render_pso(cache_key);
		}
		const char *sname = shader->name.length() > 0 ? shader->name.get_data() : "<unnamed>";
		if (error != nullptr) {
			const char *err_desc = (error->localizedDescription() != nullptr && error->localizedDescription()->utf8String() != nullptr)
					? error->localizedDescription()->utf8String()
					: "unknown error";
			ERR_FAIL_V_MSG(PipelineID(), vformat("error creating render pipeline for shader '%s': %s", String::utf8(sname), String::utf8(err_desc)));
		}
		ERR_FAIL_V_MSG(PipelineID(), vformat("Failed to create render pipeline state for shader '%s'", String::utf8(sname)));
	}
#ifdef __APPLE__
	apple_cold_pso_relief_guard.compiled_cold = !arc_probed_hit;
#endif
	if (arc && !needs_frag_slot_remap) {
		if (arc_probed_hit) {
			total_render_archive_hits.fetch_add(1, std::memory_order_relaxed);
		} else {
			total_render_archive_misses.fetch_add(1, std::memory_order_relaxed);
		}
	}

	render_pso_cache_misses.fetch_add(1, std::memory_order_relaxed);
	total_render_pso_cache_misses.fetch_add(1, std::memory_order_relaxed);
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (!render_pso_cache.has(cache_key) && render_pso_cache.size() >= _max_render_pso_cache_entries()) {
			const RenderPipelineCacheKey *lru_key = nullptr;
			uint64_t lru_tick = UINT64_MAX;
			for (const KeyValue<RenderPipelineCacheKey, RenderPipelineCacheEntry> &kv : render_pso_cache) {
				if (lru_key == nullptr || kv.value.last_used_tick < lru_tick) {
					lru_key = &kv.key;
					lru_tick = kv.value.last_used_tick;
				}
			}
			if (lru_key != nullptr) {
				RenderPipelineCacheKey evict_key = *lru_key;
				render_pso_cache.erase(evict_key);
			}
		}
		RenderPipelineCacheEntry entry;
		entry.state = pipeline->state;
		entry.depth_stencil = pipeline->depth_stencil;
		entry.sample_count = pipeline->sample_count;
		entry.raster_state = pipeline->raster_state;
		entry.last_used_tick = ++render_pso_cache_lru_clock;
		failed_render_pso_keys.erase(cache_key);
		render_pso_cache.insert(std::move(cache_key), std::move(entry));
		shader->has_cached_pso.store(true, std::memory_order_release);
	}

	// Release MTL::Function refs on descriptor, then keep MDLazyLibrary warm
	// briefly for same-frame / adjacent-frame PSO variants (Depth/Shadow/View0/View1)
	// before deferred idle eviction reclaims LLVM AIR bitcode (BUG-188B / BUG-248).
	desc.reset();
	local_archive.reset();
	if (local_vert) {
		_track_warm_lazy_library(local_vert, true);
#if TARGET_OS_OSX
		_maybe_enqueue_render_air_cache_compile(local_vert);
#endif
	}
	if (local_frag) {
		_track_warm_lazy_library(local_frag, true);
#if TARGET_OS_OSX
		_maybe_enqueue_render_air_cache_compile(local_frag);
#endif
	}
	if (render_archive_reached_cap) {
		_release_pipeline_archive_if_capped();
	}
	// On 4 GB iOS after warmup archive release, drop retained fragment compressed MSL
	// once a non-tile-fused, non-fbfetch single-output shader has compiled its PSO.
	// Multi-MRT / framebuffer-fetch / tile-fused shaders keep frag_compressed_code for
	// subpass [[color(N)]] slot remapping.
	if (tight_4gb_ios &&
			pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP &&
			archive_released_after_warmup.load(std::memory_order_acquire) &&
			!needs_frag_slot_remap &&
			!pass->is_tile_fused &&
			!shader->uses_framebuffer_fetch &&
			shader->fragment_output_mask <= 1u) {
		MutexLock shader_lock(shader->remapped_frag_mutex);
		if (shader->remapped_frag_slot_cache.is_empty() && !shader->frag_compressed_code.is_empty()) {
			shader->frag_compressed_code.clear();
			shader->frag_code_decompressed_size = 0;
			shader->frag_source_size = 0;
		}
	}

	return PipelineID(pipeline.release());
}

#pragma mark - Compute

// ----- COMMANDS -----

void RenderingDeviceDriverMetal::command_begin_compute_pass(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_begin_pass();
}

void RenderingDeviceDriverMetal::command_end_compute_pass(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_end_pass();
}

void RenderingDeviceDriverMetal::command_compute_memory_barrier(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_memory_barrier();
}

void RenderingDeviceDriverMetal::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->bind_pipeline(p_pipeline);
}

void RenderingDeviceDriverMetal::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_bind_uniform_sets(p_uniform_sets, p_shader, p_first_set_index, p_set_count, p_dynamic_offsets);
}

void RenderingDeviceDriverMetal::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_dispatch(p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverMetal::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->compute_dispatch_indirect(p_indirect_buffer, p_offset);
}

// ----- PIPELINE -----

RDD::PipelineID RenderingDeviceDriverMetal::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
#ifdef __APPLE__
	AppleColdPsoReliefGuard apple_cold_pso_relief_guard(this);
#endif
	NS::SharedPtr<NS::AutoreleasePool> autorelease_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	MDComputeShader *shader = (MDComputeShader *)(p_shader.id);

	// Fast path: unspecialized compute shaders retain their compiled PSO after
	// releasing MDLibrary / MTL::Library LLVM bitcode (BUG-185A).
	std::shared_ptr<MDLibrary> local_kernel;
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (p_specialization_constants.size() == 0 && shader->cached_unspecialized_pso) {
			MDComputePipeline *pipeline = new MDComputePipeline(shader->cached_unspecialized_pso);
			pipeline->compute_state.local = shader->local;
			pipeline->shader = shader;
			compute_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			total_compute_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			return PipelineID(pipeline);
		}
		local_kernel = shader->kernel;
	}

	const SHA256Digest *lib_key = shader->has_library_key ? &shader->library_key : (local_kernel ? local_kernel->get_cache_key() : nullptr);
	const bool can_cache = (lib_key != nullptr) && (!shader->uses_argument_buffers || shader->sets.size() <= 64);
	ComputePipelineCacheKey cache_key;
	if (can_cache) {
		cache_key.library_key = *lib_key;
		cache_key.uses_argument_buffers = shader->uses_argument_buffers;
		if (shader->uses_argument_buffers) {
			cache_key.argument_buffer_count = shader->sets.size();
			for (uint32_t i = 0; i < shader->sets.size(); ++i) {
				if (!shader->sets[i].dynamic_uniforms.is_empty()) {
					cache_key.dynamic_buffer_mask |= (uint64_t(1) << i);
				}
			}
		}
		cache_key.spec_constants.reserve(p_specialization_constants.size());
		uint32_t h = hash_murmur3_buffer(cache_key.library_key.data, sizeof(cache_key.library_key.data));
		h = hash_murmur3_one_32(cache_key.uses_argument_buffers ? 1u : 0u, h);
		h = hash_murmur3_one_32(cache_key.argument_buffer_count, h);
		h = hash_murmur3_one_64(cache_key.dynamic_buffer_mask, h);
		for (uint32_t i = 0; i < p_specialization_constants.size(); ++i) {
			PipelineSpecConstKey sk;
			sk.constant_id = p_specialization_constants[i].constant_id;
			sk.type = uint32_t(p_specialization_constants[i].type);
			sk.bits = _metal_spec_const_bits(p_specialization_constants[i]);
			h = hash_murmur3_one_32(sk.constant_id, h);
			h = hash_murmur3_one_32(sk.type, h);
			h = hash_murmur3_one_32(sk.bits, h);
			cache_key.spec_constants.push_back(sk);
		}
		cache_key.cached_hash = hash_fmix32(h);
		NS::SharedPtr<MTL::ComputePipelineState> hit_state;
		std::shared_ptr<MDLibrary> dropped_kernel;
		{
			MutexLock lock(pipeline_state_cache_mutex);
			if (ComputePipelineCacheEntry *cached = compute_pso_cache.getptr(cache_key)) {
				cached->last_used_tick = ++compute_pso_cache_lru_clock;
				hit_state = cached->state;
				if (!shader->has_specialization_constants && p_specialization_constants.size() == 0) {
					shader->cached_unspecialized_pso = hit_state;
					dropped_kernel = std::move(shader->kernel);
				}
			} else if (!archive_fail_on_miss && failed_compute_pso_keys.has(cache_key)) {
				failed_compute_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
				return PipelineID();
			}
		}
		if (hit_state) {
			if (dropped_kernel && lib_key != nullptr) {
				const SHA256Digest erase_key = *lib_key;
				_erase_prewarmed_library(erase_key);
			}
			if (dropped_kernel || local_kernel) {
				NS::SharedPtr<NS::AutoreleasePool> drop_pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
				if (dropped_kernel) {
					dropped_kernel.reset();
					total_compute_libraries_released.fetch_add(1, std::memory_order_relaxed);
				}
				local_kernel.reset();
			}
			MDComputePipeline *pipeline = new MDComputePipeline(hit_state);
			pipeline->compute_state.local = shader->local;
			pipeline->shader = shader;
			compute_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			total_compute_pso_cache_hits.fetch_add(1, std::memory_order_relaxed);
			return PipelineID(pipeline);
		}
	}

	ERR_FAIL_NULL_V_MSG(local_kernel.get(), PipelineID(), "Compute shader module has already been destroyed.");

	compute_archive_active_compiles.fetch_add(1, std::memory_order_acq_rel);
	DEFER([this]() { compute_archive_active_compiles.fetch_sub(1, std::memory_order_release); });
	os_signpost_id_t reflect_id = os_signpost_id_make_with_pointer(LOG_INTERVALS, shader);
	os_signpost_interval_begin(LOG_INTERVALS, reflect_id, "compute_pipeline_create", "shader_name=%{public}s", shader->name.get_data());
	DEFER([=]() {
		os_signpost_interval_end(LOG_INTERVALS, reflect_id, "compute_pipeline_create");
	});

	os_signpost_event_emit(LOG_DRIVER, OS_SIGNPOST_ID_EXCLUSIVE, "create_pipeline");

	Result<NS::SharedPtr<MTL::Function>> function_or_err = _create_function(local_kernel.get(), MTLSTR("main0"), p_specialization_constants);
	if (std::holds_alternative<Error>(function_or_err)) {
		if (can_cache && !archive_fail_on_miss) {
			_record_failed_compute_pso(cache_key);
		}
		return PipelineID();
	}
	NS::SharedPtr<MTL::Function> function = std::get<NS::SharedPtr<MTL::Function>>(function_or_err);

	NS::SharedPtr<MTL::ComputePipelineDescriptor> desc = NS::TransferPtr(MTL::ComputePipelineDescriptor::alloc()->init());
	desc->setComputeFunction(function.get());
	if (_enable_debug_labels) {
		desc->setLabel(conv::to_nsstring(shader->name));
	}

	if (shader->uses_argument_buffers) {
		// Set mutability of argument buffers.
		for (uint32_t i = 0; i < shader->sets.size(); i++) {
			const UniformSet &set = shader->sets[i];
			const MTL::Mutability mutability = set.dynamic_uniforms.is_empty() ? MTL::MutabilityImmutable : MTL::MutabilityMutable;
			desc->buffers()->object(i)->setMutability(mutability);
		}
	}

	// BUG-230: Do not acquire the main render archive (which marks archive_activity_this_frame
	// and resets archive_idle_frames) when this compute PSO is managed by compute_archive.
	NS::SharedPtr<MTL::BinaryArchive> local_compute_archive = can_cache ? _ensure_compute_archive(false) : NS::SharedPtr<MTL::BinaryArchive>();
	const bool managed_by_compute_archive = (local_compute_archive.get() != nullptr) ||
			(can_cache && pipeline_cache_mode != PipelineCacheMode::DISABLED);
	NS::SharedPtr<MTL::BinaryArchive> local_archive = managed_by_compute_archive ? NS::SharedPtr<MTL::BinaryArchive>() : _acquire_pipeline_archive();

	MTL::PipelineOption options = MTL::PipelineOptionNone;
	MTL::BinaryArchive *arc = local_archive.get();
	MTL::BinaryArchive *compute_arc = local_compute_archive.get();
	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::ComputePipelineState> state;

	NS::SharedPtr<MTL::BinaryArchive> local_compute_layers[MAX_READONLY_ARCHIVE_LAYERS];
	uint32_t local_compute_layer_count = 0;
	bool already_in_compute_archive = false;
	bool compute_arc_probed_hit = false;
	bool compute_archive_reached_cap = false;
	bool render_archive_reached_cap = false;
	if (compute_arc) {
		MutexLock lock(compute_archive_mutex);
		if (compute_archive.get() == compute_arc) {
			already_in_compute_archive = compute_archive_known_keys.has(cache_key);
			local_compute_layer_count = compute_archive_readonly_count;
			for (uint32_t li = 0; li < local_compute_layer_count; ++li) {
				local_compute_layers[li] = compute_archive_readonly_layers[li];
			}
		}
	}

	if (arc || compute_arc) {
		if (archive_fail_on_miss) {
			options |= MTL::PipelineOptionFailOnBinaryArchiveMiss;
		}
		// Shared locks allow concurrent multi-threaded Metal PSO compilation;
		// strict lock order: archive_serialize_mutex -> compute_archive_serialize_mutex -> *_mutex.
		// On interactive frames (!archive_fail_on_miss), use try_to_lock so pipeline creation
		// never stalls behind a background serializeToURL() flush.
		{
			std::shared_lock<std::shared_mutex> main_read_lock(archive_serialize_mutex, std::defer_lock);
			std::shared_lock<std::shared_mutex> compute_read_lock(compute_archive_serialize_mutex, std::defer_lock);
			bool locked_arc = false;
			bool locked_compute = false;
			if (arc && !compute_arc) {
				locked_arc = archive_fail_on_miss ? (main_read_lock.lock(), true) : main_read_lock.try_lock();
			}
			if (compute_arc) {
				locked_compute = archive_fail_on_miss ? (compute_read_lock.lock(), true) : compute_read_lock.try_lock();
			}
			NS::Object *arc_objs[MAX_READONLY_ARCHIVE_LAYERS + 2];
			NS::UInteger arc_count = 0;
			for (uint32_t li = 0; li < local_compute_layer_count; ++li) {
				if (local_compute_layers[li]) {
					arc_objs[arc_count++] = local_compute_layers[li].get();
				}
			}
			if (compute_arc && locked_compute) {
				arc_objs[arc_count++] = compute_arc;
			}
			if (arc && !compute_arc && locked_arc) {
				arc_objs[arc_count++] = arc;
			}
			if (arc_count > 0) {
				NS::SharedPtr<NS::Array> archives = NS::TransferPtr(NS::Array::array(arc_objs, arc_count)->retain());
				desc->setBinaryArchives(archives.get());
			}
			if (arc_count > 0 && !archive_fail_on_miss) {
				NS::Error *probe_err = nullptr;
				state = NS::TransferPtr(device->newComputePipelineState(desc.get(), MTL::PipelineOptionFailOnBinaryArchiveMiss, nullptr, &probe_err));
				if (probe_err == nullptr && state) {
					compute_arc_probed_hit = true;
				} else {
					state.reset();
				}
			} else if (archive_fail_on_miss) {
				state = NS::TransferPtr(device->newComputePipelineState(desc.get(), options, nullptr, &error));
				compute_arc_probed_hit = error == nullptr && state;
			}
		}
		if (!state && !archive_fail_on_miss) {
			desc->setBinaryArchives(nullptr);
#if defined(IOS_ENABLED)
			MutexLock ios_compile_lock(ios_pso_compile_mutex);
#endif
			state = NS::TransferPtr(device->newComputePipelineState(desc.get(), options, nullptr, &error));
		}

		if (error == nullptr && state) {
			if (already_in_compute_archive || compute_arc_probed_hit) {
				total_compute_archive_hits.fetch_add(1, std::memory_order_relaxed);
				if (compute_arc_probed_hit && compute_arc) {
					MutexLock lock(compute_archive_mutex);
					if (compute_archive.get() == compute_arc) {
						compute_archive_known_keys.insert(cache_key);
					}
				}
			} else if (compute_arc && can_cache) {
				total_compute_archive_misses.fetch_add(1, std::memory_order_relaxed);
				std::unique_lock<std::shared_mutex> write_lock(compute_archive_serialize_mutex, std::try_to_lock);
				bool can_add_compute = false;
				if (write_lock.owns_lock()) {
					MutexLock lock(compute_archive_mutex);
					can_add_compute = (compute_archive.get() == compute_arc) &&
							!compute_archive_known_keys.has(cache_key) &&
							compute_archive_added_pipelines < COMPUTE_ARCHIVE_MAX_PIPELINES;
				}
				if (can_add_compute) {
					NS::Error *arc_err = nullptr;
					if (compute_arc->addComputePipelineFunctions(desc.get(), &arc_err)) {
						MutexLock lock(compute_archive_mutex);
						if (compute_archive.get() == compute_arc) {
							compute_archive_known_keys.insert(cache_key);
							++compute_archive_added_pipelines;
							compute_archive_dirty = true;
							compute_archive_idle_frames = 0;
							compute_archive_activity_this_frame = true;
							total_compute_archive_additions.fetch_add(1, std::memory_order_relaxed);
							compute_archive_reached_cap = (pipeline_cache_mode == PipelineCacheMode::RELEASE_AFTER_WARMUP) &&
									(compute_archive_added_pipelines >= COMPUTE_ARCHIVE_MAX_PIPELINES);
						}
					} else if (arc_err != nullptr) {
						print_verbose(String("Metal compute binary archive addComputePipelineFunctions skipped: ") + arc_err->localizedDescription()->utf8String());
					}
				}
			}
			// Do NOT add compute pipelines into the render binary archive (`arc`):
			// Metal 4.0 / Apple9 `MTLBinaryArchive::serializeToURL` rejects mixed
			// render+compute archives with "expecting 'fragment' stage in pipeline".
		}
	} else {
		if (archive_fail_on_miss) {
			ERR_FAIL_V_MSG(PipelineID(), "Missing Metal compute pipeline archive.");
		}
#if defined(IOS_ENABLED)
		MutexLock ios_compile_lock(ios_pso_compile_mutex);
#endif
		state = NS::TransferPtr(device->newComputePipelineState(desc.get(), options, nullptr, &error));
	}
	if (error != nullptr || !state) {
		if (can_cache && !archive_fail_on_miss) {
			_record_failed_compute_pso(cache_key);
		}
		const char *sname = shader->name.length() > 0 ? shader->name.get_data() : "<unnamed>";
		if (error != nullptr) {
			const char *err_desc = (error->localizedDescription() != nullptr && error->localizedDescription()->utf8String() != nullptr)
					? error->localizedDescription()->utf8String()
					: "unknown error";
			ERR_FAIL_V_MSG(PipelineID(), vformat("error creating compute pipeline for shader '%s': %s", String::utf8(sname), String::utf8(err_desc)));
		}
		ERR_FAIL_V_MSG(PipelineID(), vformat("Failed to create compute pipeline state for shader '%s'", String::utf8(sname)));
	}
#ifdef __APPLE__
	apple_cold_pso_relief_guard.compiled_cold = !(already_in_compute_archive || compute_arc_probed_hit);
#endif

	compute_pso_cache_misses.fetch_add(1, std::memory_order_relaxed);
	total_compute_pso_cache_misses.fetch_add(1, std::memory_order_relaxed);
	std::shared_ptr<MDLibrary> dropped_kernel;
	{
		MutexLock lock(pipeline_state_cache_mutex);
		if (can_cache) {
			const bool inserted_new = !compute_pso_cache.has(cache_key);
			if (inserted_new && compute_pso_cache.size() >= _max_compute_pso_cache_entries()) {
				const ComputePipelineCacheKey *lru_key = nullptr;
				uint64_t lru_tick = UINT64_MAX;
				for (const KeyValue<ComputePipelineCacheKey, ComputePipelineCacheEntry> &kv : compute_pso_cache) {
					if (lru_key == nullptr || kv.value.last_used_tick < lru_tick) {
						lru_key = &kv.key;
						lru_tick = kv.value.last_used_tick;
					}
				}
				if (lru_key != nullptr) {
					ComputePipelineCacheKey evict_key = *lru_key;
					if (compute_pso_cache.erase(evict_key)) {
						total_compute_pso_cache_evictions.fetch_add(1, std::memory_order_relaxed);
					}
					if (LocalVector<ComputePipelineCacheKey> *lib_keys = compute_pso_keys_by_library.getptr(evict_key.library_key)) {
						for (uint32_t k = 0; k < lib_keys->size(); ++k) {
							if ((*lib_keys)[k] == evict_key) {
								lib_keys->remove_at_unordered(k);
								break;
							}
						}
						if (lib_keys->is_empty()) {
							compute_pso_keys_by_library.erase(evict_key.library_key);
						}
					}
				}
			}
			ComputePipelineCacheEntry entry;
			entry.state = state;
			entry.last_used_tick = ++compute_pso_cache_lru_clock;
			ComputePipelineCacheKey key_copy;
			if (inserted_new) {
				key_copy = cache_key;
			}
			_erase_failed_compute_pso_locked(cache_key);
			compute_pso_cache.insert(std::move(cache_key), std::move(entry));
			if (inserted_new) {
				compute_pso_keys_by_library[key_copy.library_key].push_back(std::move(key_copy));
			}
		}
		if (!shader->has_specialization_constants && p_specialization_constants.size() == 0) {
			shader->cached_unspecialized_pso = state;
			dropped_kernel = std::move(shader->kernel);
		}
	}
	// Drop descriptor & MTL::Function refs before releasing MDLibrary / MTL::Library LLVM bitcode.
	desc.reset();
	function.reset();
	local_compute_archive.reset();
	local_archive.reset();
	if (dropped_kernel) {
		if (lib_key != nullptr) {
			const SHA256Digest erase_key = *lib_key;
			_erase_prewarmed_library(erase_key);
		}
		dropped_kernel.reset();
		total_compute_libraries_released.fetch_add(1, std::memory_order_relaxed);
	} else if (local_kernel) {
		if (is_local_rendering_device() && last_segment_frame.load(std::memory_order_relaxed) == 0u && _frames_drawn == 0u) {
			if (local_kernel->release_loaded_library()) {
				total_lazy_libraries_unloaded.fetch_add(1, std::memory_order_relaxed);
			}
		} else {
			_track_warm_lazy_library(local_kernel, false);
		}
	}
	local_kernel.reset();
	if (compute_archive_reached_cap) {
		_release_compute_archive_if_capped();
	}
	if (render_archive_reached_cap) {
		_release_pipeline_archive_if_capped();
	}

	MDComputePipeline *pipeline = new MDComputePipeline(state);
	pipeline->compute_state.local = shader->local;
	pipeline->shader = shader;

	return PipelineID(pipeline);
}

#pragma mark - Raytracing

// ----- ACCELERATION STRUCTURE -----

// RD suballocates several builds in a single mapped buffer. Metal requires
// every build offset to be 64-byte aligned. The tail is CPU-only build data.
struct alignas(64) MDInstanceRecord {
	MTL::AccelerationStructureUserIDInstanceDescriptor instance;
	MDAccelerationStructure *blas = nullptr;
};
static_assert(sizeof(MDInstanceRecord) == 128);

static RDD::AccelerationStructureID create_metal_as(MTL::Device *p_device, MTL::AccelerationStructureDescriptor *p_desc, BitField<RDD::AccelerationStructureFlagBits> p_flags) {
	if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT)) {
		p_desc->setUsage(MTL::AccelerationStructureUsagePreferFastBuild);
	}
	const auto sizes = p_device->accelerationStructureSizes(p_desc);
	ERR_FAIL_COND_V(!sizes.accelerationStructureSize || sizes.buildScratchBufferSize > UINT32_MAX, RDD::AccelerationStructureID());
	auto *resource = p_device->newAccelerationStructure(sizes.accelerationStructureSize);
	ERR_FAIL_NULL_V(resource, RDD::AccelerationStructureID());
	auto *as = memnew(MDAccelerationStructure);
	as->resource = NS::TransferPtr(resource);
	as->descriptor = NS::RetainPtr(p_desc);
	as->scratch_size = MAX(256u, uint32_t(sizes.buildScratchBufferSize));
	return RDD::AccelerationStructureID(as);
}

bool RenderingDeviceDriverMetal::blas_format_supported(DataFormat p_format) const {
	return device_properties->features.supports_ray_query && (p_format == DATA_FORMAT_R32G32B32_SFLOAT || p_format == DATA_FORMAT_R16G16B16A16_UNORM);
}

RDD::AccelerationStructureID RenderingDeviceDriverMetal::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	LocalVector<NS::Object *> triangles;
	for (uint32_t i = 0; i < p_geometries.size(); ++i) {
		const auto &g = p_geometries[i];
		ERR_FAIL_COND_V(!blas_format_supported(g.vertex_format), AccelerationStructureID());
		auto *tri = MTL::AccelerationStructureTriangleGeometryDescriptor::descriptor();
		tri->setVertexBuffer(((BufferInfo *)g.vertex_buffer.id)->buffer.get());
		tri->setVertexBufferOffset(g.vertex_offset);
		tri->setVertexStride(g.vertex_stride);
		tri->setVertexFormat(g.vertex_format == DATA_FORMAT_R32G32B32_SFLOAT ? MTL::AttributeFormatFloat3 : MTL::AttributeFormatUShort4Normalized);
		tri->setOpaque(g.flags.has_flag(ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT));
		if (g.index_buffer) {
			tri->setIndexBuffer(((BufferInfo *)g.index_buffer.id)->buffer.get());
			tri->setIndexBufferOffset(g.index_offset);
			tri->setIndexType(g.index_format == INDEX_BUFFER_FORMAT_UINT16 ? MTL::IndexTypeUInt16 : MTL::IndexTypeUInt32);
		}
		tri->setTriangleCount((g.index_buffer ? g.index_count : g.vertex_count) / 3);
		triangles.push_back(tri);
	}
	auto *desc = MTL::PrimitiveAccelerationStructureDescriptor::descriptor();
	desc->setGeometryDescriptors(NS::Array::array(triangles.ptr(), triangles.size()));
	return create_metal_as(device, desc, p_flags);
}

RDD::AccelerationStructureID RenderingDeviceDriverMetal::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
	auto *desc = MTL::InstanceAccelerationStructureDescriptor::descriptor();
	desc->setInstanceDescriptorType(MTL::AccelerationStructureInstanceDescriptorTypeUserID);
	desc->setInstanceDescriptorStride(sizeof(MDInstanceRecord));
	desc->setInstanceCount(p_max_instance_count);
	return create_metal_as(device, desc, p_flags);
}

void RenderingDeviceDriverMetal::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
	MDInstanceRecord record{};
	auto &out = record.instance;
	for (int c = 0; c < 4; ++c) {
		const Vector3 v = c == 3 ? p_instance.transform.origin : p_instance.transform.basis.get_column(c);
		out.transformationMatrix[c] = MTL::PackedFloat3(v.x, v.y, v.z);
	}
	// Metal and RD assign the same four bits to culling, winding and opacity.
	out.options = MTL::AccelerationStructureInstanceOptions(uint64_t(p_instance.flags));
	out.mask = p_instance.mask;
	out.intersectionFunctionTableOffset = 0;
	out.userID = p_instance.id;
	record.blas = (MDAccelerationStructure *)p_instance.blas.id;
	memcpy(r_driver_instance, &record, sizeof(record));
}

void RenderingDeviceDriverMetal::acceleration_structure_free(RDD::AccelerationStructureID p_acceleration_structure) {
	memdelete((MDAccelerationStructure *)p_acceleration_structure.id);
}

uint32_t RenderingDeviceDriverMetal::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) {
	return ((MDAccelerationStructure *)p_acceleration_structure.id)->scratch_size;
}

// ----- PIPELINE -----

RDD::RaytracingPipelineID RenderingDeviceDriverMetal::raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) {
	ERR_FAIL_V_MSG(RaytracingPipelineID(), "Ray tracing is not currently supported by the Metal driver.");
}

void RenderingDeviceDriverMetal::raytracing_pipeline_free(RDD::RaytracingPipelineID p_pipeline) {
	ERR_FAIL_MSG("Ray tracing is not currently supported by the Metal driver.");
}

bool RenderingDeviceDriverMetal::raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) {
	ERR_FAIL_V_MSG(false, "Ray tracing is not currently supported by the Metal driver.");
}

// ----- COMMANDS -----

void RenderingDeviceDriverMetal::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) {
	auto *cmd = (MDCommandBufferBase *)p_cmd_buffer.id;
	cmd->build_acceleration_structure((MDAccelerationStructure *)p_acceleration_structure.id, ((BufferInfo *)p_scratch_buffer.id)->buffer.get());
}

void RenderingDeviceDriverMetal::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) {
	auto *as = (MDAccelerationStructure *)p_acceleration_structure.id;
	auto *desc = static_cast<MTL::InstanceAccelerationStructureDescriptor *>(as->descriptor.get());
	MTL::Buffer *buffer = ((BufferInfo *)p_instance_buffer.id)->buffer.get();
	auto *records = (MDInstanceRecord *)((uint8_t *)buffer->contents() + p_instance_offset);
	as->children.clear();
	HashMap<MDAccelerationStructure *, uint32_t> indices;
	for (uint32_t i = 0; i < p_instance_count; ++i) {
		auto &record = records[i];
		if (!record.blas) {
			record.instance.mask = 0;
			record.instance.accelerationStructureIndex = 0;
			continue;
		}
		const uint32_t *index = indices.getptr(record.blas);
		if (!index) {
			index = &indices.insert(record.blas, as->children.size())->value;
			as->children.push_back(record.blas->resource.get());
		}
		record.instance.accelerationStructureIndex = *index;
	}
	desc->setInstancedAccelerationStructures(NS::Array::array((NS::Object *const *)as->children.ptr(), as->children.size()));
	desc->setInstanceDescriptorBuffer(buffer);
	desc->setInstanceDescriptorBufferOffset(p_instance_offset);
	desc->setInstanceCount(p_instance_count);
	command_build_blas(p_cmd_buffer, p_acceleration_structure, p_scratch_buffer);
}

void RenderingDeviceDriverMetal::command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) {
	ERR_FAIL_MSG("Ray tracing is not currently supported by the Metal driver.");
}

void RenderingDeviceDriverMetal::command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	ERR_FAIL_MSG("Ray tracing is not currently supported by the Metal driver.");
}

void RenderingDeviceDriverMetal::command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	ERR_FAIL_MSG("Ray tracing is not currently supported by the Metal driver.");
}

#pragma mark - Queries

// ----- TIMESTAMP -----

RDD::QueryPoolID RenderingDeviceDriverMetal::timestamp_query_pool_create(uint32_t p_query_count) {
	return QueryPoolID(1);
}

void RenderingDeviceDriverMetal::timestamp_query_pool_free(QueryPoolID p_pool_id) {
}

void RenderingDeviceDriverMetal::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	// Metal doesn't support timestamp queries, so we just clear the buffer.
	bzero(r_results, p_query_count * sizeof(uint64_t));
}

uint64_t RenderingDeviceDriverMetal::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result;
}

void RenderingDeviceDriverMetal::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
}

void RenderingDeviceDriverMetal::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
}

#pragma mark - Labels

void RenderingDeviceDriverMetal::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->begin_label(p_label_name, p_color);
}

void RenderingDeviceDriverMetal::command_end_label(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	cb->end_label();
}

void RenderingDeviceDriverMetal::command_group_end(CommandBufferID p_cmd_buffer) {
	MDCommandBufferBase *cb = (MDCommandBufferBase *)(p_cmd_buffer.id);
	// Closing the encoder here is what guarantees no encoder straddles a level
	// boundary, which is what makes per-encoder fences sufficient.
	cb->end();
	cb->advance_sync_level();
}

#pragma mark - Debug

void RenderingDeviceDriverMetal::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
	// TODO: Implement.
}

#pragma mark - Submission

void RenderingDeviceDriverMetal::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	_frame_index = p_frame_index;
	_frames_drawn = p_frames_drawn;
	const uint32_t prev_segment_frame = last_segment_frame.load(std::memory_order_relaxed);
	uint32_t effective_frame = p_frames_drawn;
	if (is_local_rendering_device()) {
		if (effective_frame <= prev_segment_frame && p_frames_drawn > 0u) {
			effective_frame = prev_segment_frame + 1u;
		}
	}
	last_segment_frame.store(effective_frame, std::memory_order_relaxed);
	const bool advanced_real_frame = (effective_frame > 0u) && (effective_frame != prev_segment_frame);
	if (advanced_real_frame) {
		_maybe_release_pipeline_archive(effective_frame);
		_maybe_flush_compute_archive();
		(void)_sweep_warm_lazy_libraries(effective_frame, false);
#if defined(IOS_ENABLED)
		_ios_maybe_relief_after_cold_pso_burst(effective_frame);
#endif
	}
	if (allocator != nullptr && (is_local_rendering_device() || effective_frame != prev_segment_frame || effective_frame == 0u)) {
		_trim_arg_buffer_arena_idle();
		allocator->trim_idle();
	}
	if (!is_local_rendering_device() && advanced_real_frame) {
		LocalDriverRegistry &reg = get_local_driver_registry();
		if (unlikely(reg.count.load(std::memory_order_acquire) != 0u)) {
			MutexLock lock(reg.mutex);
			for (RenderingDeviceDriverMetal *local_drv : reg.drivers) {
				if (local_drv != nullptr && local_drv != this) {
					local_drv->_tick_local_idle_maintenance();
				}
			}
		}
	}
}

void RenderingDeviceDriverMetal::end_segment() {
	const Error error = end_segment_checked();
	ERR_FAIL_COND_MSG(error != OK, "Metal copy queue segment completion was refused.");
}

Error RenderingDeviceDriverMetal::end_segment_checked(bool p_nonblocking) {
	Error err = OK;
	{
		MutexLock lock(copy_queue_mutex);
		err = _copy_queue_flush(p_nonblocking);
	}
	if (err == OK && is_local_rendering_device() && allocator != nullptr) {
		allocator->trim_idle();
	}
	return err;
}

#pragma mark - Misc

void RenderingDeviceDriverMetal::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	if (!_enable_debug_labels) {
		return;
	}
	NS::String *label = conv::to_nsstring(p_name);

	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			TextureInfo *tex_info = (TextureInfo *)p_driver_id.id;
			if (!tex_info->rasterization_rate_map) {
				tex_info->texture.get()->setLabel(label);
			}
		} break;
		case OBJECT_TYPE_SAMPLER: {
			// Can't set label after creation.
		} break;
		case OBJECT_TYPE_BUFFER: {
			const BufferInfo *buf_info = (const BufferInfo *)p_driver_id.id;
			buf_info->buffer.get()->setLabel(label);
		} break;
		case OBJECT_TYPE_SHADER: {
			MDShader *shader = (MDShader *)(p_driver_id.id);
			if (MDRenderShader *rs = dynamic_cast<MDRenderShader *>(shader); rs != nullptr) {
				std::shared_ptr<MDLibrary> vert_lib;
				std::shared_ptr<MDLibrary> frag_lib;
				{
					MutexLock lock(pipeline_state_cache_mutex);
					vert_lib = rs->vert;
					frag_lib = rs->frag;
				}
				if (vert_lib) {
					vert_lib->set_label(label);
				}
				if (frag_lib) {
					frag_lib->set_label(label);
				}
			} else if (MDComputeShader *cs = dynamic_cast<MDComputeShader *>(shader); cs != nullptr) {
				std::shared_ptr<MDLibrary> kernel_lib;
				{
					MutexLock lock(pipeline_state_cache_mutex);
					kernel_lib = cs->kernel;
				}
				if (kernel_lib) {
					kernel_lib->set_label(label);
				}
			} else {
				DEV_ASSERT(false);
			}
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			MDUniformSet *set = (MDUniformSet *)(p_driver_id.id);
			if (set->arg_arena_bucket == UINT16_MAX && set->arg_buffer.buffer) {
				set->arg_buffer.buffer->setLabel(label);
			}
		} break;
		case OBJECT_TYPE_PIPELINE: {
			// Can't set label after creation.
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}
}

uint64_t RenderingDeviceDriverMetal::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	switch (p_type) {
		case DRIVER_RESOURCE_LOGICAL_DEVICE: {
			return (uint64_t)(uintptr_t)device;
		}
		case DRIVER_RESOURCE_PHYSICAL_DEVICE: {
			return 0;
		}
		case DRIVER_RESOURCE_TOPMOST_OBJECT: {
			return 0;
		}
		case DRIVER_RESOURCE_COMMAND_QUEUE: {
			return (uint64_t)(uintptr_t)get_command_queue();
		}
		case DRIVER_RESOURCE_QUEUE_FAMILY: {
			return 0;
		}
		case DRIVER_RESOURCE_TEXTURE: {
			if (p_driver_id.id == 0) {
				return 0;
			}
			TextureInfo *tex_info = (TextureInfo *)p_driver_id.id;
			return (uint64_t)(uintptr_t)tex_info->texture.get();
		}
		case DRIVER_RESOURCE_TEXTURE_VIEW: {
			if (p_driver_id.id == 0) {
				return 0;
			}
			TextureInfo *tex_info = (TextureInfo *)p_driver_id.id;
			return (uint64_t)(uintptr_t)tex_info->texture.get();
		}
		case DRIVER_RESOURCE_TEXTURE_DATA_FORMAT: {
			return 0;
		}
		case DRIVER_RESOURCE_SAMPLER: {
			return p_driver_id.id;
		}
		case DRIVER_RESOURCE_UNIFORM_SET: {
			return 0;
		}
		case DRIVER_RESOURCE_BUFFER: {
			if (p_driver_id.id == 0) {
				return 0;
			}
			const BufferInfo *buf_info = (const BufferInfo *)p_driver_id.id;
			return (uint64_t)(uintptr_t)buf_info->buffer.get();
		}
		case DRIVER_RESOURCE_COMPUTE_PIPELINE: {
			MDComputePipeline *pipeline = (MDComputePipeline *)(p_driver_id.id);
			return (uint64_t)(uintptr_t)pipeline->state.get();
		}
		case DRIVER_RESOURCE_RENDER_PIPELINE: {
			MDRenderPipeline *pipeline = (MDRenderPipeline *)(p_driver_id.id);
			return (uint64_t)(uintptr_t)pipeline->state.get();
		}
		default: {
			return 0;
		}
	}
}

Error RenderingDeviceDriverMetal::_copy_queue_copy_to_buffer(Span<uint8_t> p_src_data, MTL::Buffer *p_dst_buffer, uint64_t p_dst_offset) {
	MutexLock lock(copy_queue_mutex);
	if (copy_queue_completion_record) {
		const Error error = _copy_queue_flush();
		if (error != OK) {
			return error;
		}
	}
	if (_copy_queue_buffer_available() < p_src_data.size()) {
		const Error error = _copy_queue_flush();
		if (error != OK) {
			return error;
		}
	}

	MTL::BlitCommandEncoder *blit_encoder = _copy_queue_blit_encoder();

	memcpy(_copy_queue_buffer_ptr(), p_src_data.ptr(), p_src_data.size());

	blit_encoder->copyFromBuffer(copy_queue_buffer.buffer.get(), copy_queue_buffer_offset, p_dst_buffer, p_dst_offset, p_src_data.size());

	_copy_queue_buffer_consume(p_src_data.size());
	return OK;
}

Error RenderingDeviceDriverMetal::qualification_prepare_segment(QueueCallReport &report, bool p_nonblocking) {
	report = {};
	if (p_nonblocking) {
		if (!copy_queue_mutex.try_lock()) {
			return ERR_BUSY;
		}
	} else {
		copy_queue_mutex.lock();
	}
	struct Unlock {
		Mutex &mutex;
		~Unlock() { mutex.unlock(); }
	} copy_unlock{ copy_queue_mutex };
	if (!copy_queue_blit_encoder && !copy_queue_completion_record) {
		return OK;
	}
	if (p_nonblocking) {
		if (!completion_records_mutex.try_lock()) {
			return ERR_BUSY;
		}
	} else {
		completion_records_mutex.lock();
	}
	CompletionRecord *record = copy_queue_completion_record;
	if (!record) {
		// Reserve the exact callback identity and transfer one observer to the Frame
		// before this original queue commits. Refusal is still zero native effects.
		record = register_completion_record(copy_queue_command_buffer.get(), 0, true, true);
		if (!record) {
			completion_records_mutex.unlock();
			return active_native_source_admission && active_native_source_admission->error != OK ? active_native_source_admission->error : ERR_PARAMETER_RANGE_ERROR;
		}
		record->observers = 1;
		copy_queue_completion_record = record;
		NativeCallFact fact;
		fact.frame_observer_owned = true;
		fact.queue_index = 2;
		fact.serial = record->serial;
		fact.issue = IssueFact::IssuedUnknown;
		fact.completion = CompletionCapability::CommandBuffer;
		fact.completion_serial = record->serial;
		report.calls.push_back(fact);
		report.issued = true;
		report.native_issue_count = 1;
		copy_queue_blit_encoder.get()->endEncoding();
		copy_queue_blit_encoder.reset();
		copy_queue_command_buffer.get()->commit();
		if (p_nonblocking) {
			completion_records_mutex.unlock();
			return ERR_BUSY;
		}
	}
	// Never hold completion_records_mutex while waiting on Metal. The completion
	// callback and native release/poll paths share this mutex; holding it across
	// waitUntilCompleted starves native_call_release indefinitely.
	completion_records_mutex.unlock();
	if (!p_nonblocking && !record->completed.load(std::memory_order_acquire)) {
		const os_signpost_id_t qa_signpost_CopyQueueWait = os_signpost_id_generate(LOG_DRIVER);
		os_signpost_interval_begin(LOG_DRIVER, qa_signpost_CopyQueueWait, "CopyQueueWait");
		copy_queue_command_buffer.get()->waitUntilCompleted();
		os_signpost_interval_end(LOG_DRIVER, qa_signpost_CopyQueueWait, "CopyQueueWait");
		publish_command_buffer_status(record, copy_queue_command_buffer.get());
	}
	if (!record->completed.load(std::memory_order_acquire)) {
		return ERR_BUSY;
	}
	if (record->failed.load(std::memory_order_relaxed)) {
		return FAILED;
	}
	completion_records_mutex.lock();
	if (!record->completed.load(std::memory_order_acquire)) {
		completion_records_mutex.unlock();
		return ERR_BUSY;
	}
	if (record->failed.load(std::memory_order_relaxed)) {
		completion_records_mutex.unlock();
		return FAILED;
	}
	// Original staging bytes cannot be reused before this actual callback.
	// Frame/ticket observers keep the same source alive after owner retirement.
	record->retired.store(true);
	copy_queue_completion_record = nullptr;
	copy_queue_command_buffer.reset();
	copy_queue_buffer_offset = 0;
	if (!record->observers) {
		for (uint32_t i = 0; i < completion_records.size(); ++i) {
			if (completion_records[i] == record) {
				completion_records.remove_at(i);
				break;
			}
		}
		release_completion_record(record);
	}
	completion_records_mutex.unlock();
	return OK;
}

Error RenderingDeviceDriverMetal::_copy_queue_flush(bool p_nonblocking) {
	// Reuse this original copy queue's existing CompletionRecord issuer and
	// prepare path. Admission precedes registration, endEncoding and commit;
	// refusal leaves the encoder, staging bytes and destination custody intact.
	QueueCallReport report;
	const Error error = qualification_prepare_segment(report, p_nonblocking || !native_source_can_block());
	if (!report.calls.is_empty()) {
		report.error = error == ERR_BUSY ? OK : error;
		// prepare transfers one real observer. The existing Frame keeps it
		// even on a failed native prefix; outside an RD scope return it here.
#ifdef TESTS_ENABLED
		if (OS::get_singleton()->has_environment("GODOT_QUALIFICATION_CAPACITY_TRACE")) {
			print_line(vformat("QCAP source=copy_queue_flush original_completion_record=1 serial=%d native_issues=%d", report.calls[0].serial, report.native_issue_count));
		}
#endif
		if (!capture_hidden_native_source(report)) {
			for (const auto &call : report.calls) {
				const Error released = native_call_release(call.serial);
				CRASH_COND(released != OK);
			}
		}
	}
	return error;
}

Error RenderingDeviceDriverMetal::_copy_queue_initialize() {
	DEV_ASSERT(!copy_queue);

	copy_queue = NS::TransferPtr(device->newCommandQueue());
	ERR_FAIL_COND_V(!copy_queue, ERR_CANT_CREATE);
	copy_queue.get()->setLabel(MTLSTR("Copy Command Queue"));

	// Reserve 1 MiB for copy commands. If the buffer fills, it will be flushed automatically.
	copy_queue_buffer = allocator->new_buffer(1024 * 1024, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked);
	ERR_FAIL_COND_V(!copy_queue_buffer.buffer, ERR_CANT_CREATE);
	copy_queue_buffer.buffer.get()->setLabel(MTLSTR("Copy Command Scratch Buffer"));

	return OK;
}

void RenderingDeviceDriverMetal::trim_memory_pressure() {
	(void)_sweep_warm_lazy_libraries(0, true);
	_trim_arg_buffer_arena_idle();
	if (allocator != nullptr) {
		allocator->trim_idle(true);
	}
}

uint64_t RenderingDeviceDriverMetal::get_total_memory_used() {
	return device->currentAllocatedSize();
}

uint64_t RenderingDeviceDriverMetal::get_lazily_memory_used() {
	return 0; // TODO: Track this (grep for memoryless in Godot's Metal backend).
}

uint64_t RenderingDeviceDriverMetal::limit_get(Limit p_limit) {
	const MetalDeviceProperties &props = (*device_properties);
	const MetalLimits &limits = props.limits;
	uint64_t safe_unbounded = ((uint64_t)1 << 30);
#if defined(DEV_ENABLED)
#define UNKNOWN(NAME) \
	case NAME: \
		WARN_PRINT_ONCE("Returning maximum value for unknown limit " #NAME "."); \
		return safe_unbounded;
#else
#define UNKNOWN(NAME) \
	case NAME: \
		return safe_unbounded
#endif

	// clang-format off
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return limits.maxBoundDescriptorSets;
		case LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS:
			return limits.maxColorAttachments;
		case LIMIT_MAX_TEXTURES_PER_UNIFORM_SET:
			return limits.maxTexturesPerArgumentBuffer;
		case LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET:
			return limits.maxSamplersPerArgumentBuffer;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET:
			return limits.maxBuffersPerArgumentBuffer;
		case LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET:
			return limits.maxTexturesPerArgumentBuffer;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET:
			return limits.maxBuffersPerArgumentBuffer;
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
			return limits.maxTexturesPerArgumentBuffer;
		case LIMIT_MAX_SAMPLERS_PER_SHADER_STAGE:
			return limits.maxSamplersPerArgumentBuffer;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE:
			return limits.maxBuffersPerArgumentBuffer;
		case LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE:
			return limits.maxTexturesPerArgumentBuffer;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_SHADER_STAGE:
			return limits.maxBuffersPerArgumentBuffer;
		case LIMIT_MAX_PUSH_CONSTANT_SIZE:
			return limits.maxBufferLength;
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return limits.maxBufferLength;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTE_OFFSET:
			return limits.maxVertexDescriptorLayoutStride;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTES:
			return limits.maxVertexInputAttributes;
		case LIMIT_MAX_VERTEX_INPUT_BINDINGS:
			return limits.maxVertexInputBindings;
		case LIMIT_MAX_VERTEX_INPUT_BINDING_STRIDE:
			return limits.maxVertexInputBindingStride;
		case LIMIT_MIN_UNIFORM_BUFFER_OFFSET_ALIGNMENT:
			return limits.minUniformBufferOffsetAlignment;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return limits.maxComputeWorkGroupCount.width;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return limits.maxComputeWorkGroupCount.height;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return limits.maxComputeWorkGroupCount.depth;
		case LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS:
			return std::max({ limits.maxThreadsPerThreadGroup.width, limits.maxThreadsPerThreadGroup.height, limits.maxThreadsPerThreadGroup.depth });
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return limits.maxThreadsPerThreadGroup.width;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return limits.maxThreadsPerThreadGroup.height;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return limits.maxThreadsPerThreadGroup.depth;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return limits.maxThreadGroupMemoryAllocation;
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_X:
			return limits.maxViewportDimensionX;
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_Y:
			return limits.maxViewportDimensionY;
		case LIMIT_SUBGROUP_SIZE:
			// MoltenVK sets the subgroupSize to the same as the maxSubgroupSize.
			return limits.maxSubgroupSize;
		case LIMIT_SUBGROUP_MIN_SIZE:
			return limits.minSubgroupSize;
		case LIMIT_SUBGROUP_MAX_SIZE:
			return limits.maxSubgroupSize;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return (uint64_t)limits.subgroupSupportedShaderStages;
		case LIMIT_SUBGROUP_OPERATIONS:
			return (uint64_t)limits.subgroupSupportedOperations;
		case LIMIT_METALFX_TEMPORAL_SCALER_MIN_SCALE:
			return (uint64_t)((1.0 / limits.temporalScalerInputContentMaxScale) * 1000'000);
		case LIMIT_METALFX_TEMPORAL_SCALER_MAX_SCALE:
			return (uint64_t)((1.0 / limits.temporalScalerInputContentMinScale) * 1000'000);
		case LIMIT_MAX_SHADER_VARYINGS:
			return limits.maxShaderVaryings;
		default: {
#ifdef DEV_ENABLED
			WARN_PRINT("Returning maximum value for unknown limit " + itos(p_limit) + ".");
#endif
			return safe_unbounded;
		}
	}
	// clang-format on
	return 0;
}

uint64_t RenderingDeviceDriverMetal::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_ACCELERATION_STRUCTURE_INSTANCE_SIZE:
			return sizeof(MDInstanceRecord);
		case API_TRAIT_HONORS_PIPELINE_BARRIERS:
			return sync_mode == Barriers;
		case API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE:
			return true;
		case API_TRAIT_TEXTURE_CLEARS_WITH_COPY_ENGINE:
			return false;
		case API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS:
			return false;
		case API_TRAIT_COALESCE_COMPUTE_PASSES:
			return sync_mode == Barriers;
		case API_TRAIT_LEVEL_FENCE_SYNCHRONIZATION:
			return sync_mode == Barriers;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverMetal::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return true;
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			return true;
		case SUPPORTS_RAY_QUERY:
			return device_properties->features.supports_ray_query;
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			return device_properties->features.supports_gpu_address;
		case SUPPORTS_METALFX_SPATIAL:
			return device_properties->features.metal_fx_spatial;
		case SUPPORTS_METALFX_TEMPORAL:
			return device_properties->features.metal_fx_temporal;
		case SUPPORTS_HDR_OUTPUT:
			return true;
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
			return device_properties->features.supports_native_image_atomics;
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return true;
		case SUPPORTS_POINT_SIZE:
			return true;
		case SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE:
			return device_properties->features.supports_msaa_depth_resolve;
		case SUPPORTS_RASTERIZATION_RATE_MAP: {
			bool is_supported = device->supportsRasterizationRateMap(1);
#if defined(VISIONOS_ENABLED)
			// We need to support 2 layers on visionOS. Using more than 2 layers shouldn't be needed.
			is_supported &= device->supportsRasterizationRateMap(2);
#endif
			return is_supported;
		}
		case SUPPORTS_GPU_MAPPABLE_BUFFER:
			return true;
		case SUPPORTS_DUAL_SRC_BLEND:
			return true;
		case SUPPORTS_COLOR_INPUT_SELF_READ:
			return device->supportsFamily(MTL::GPUFamilyApple2) &&
					(OS::get_singleton() == nullptr || OS::get_singleton()->get_environment("GODOT_MTL_DISABLE_FBFETCH") != "1");
		default:
			return false;
	}
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverMetal::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverMetal::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverMetal::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverMetal::get_api_version() const {
	return vformat("%d.%d", capabilities.version_major, capabilities.version_minor);
}

String RenderingDeviceDriverMetal::get_pipeline_cache_uuid() const {
	return pipeline_cache_id;
}

const RDD::Capabilities &RenderingDeviceDriverMetal::get_capabilities() const {
	return capabilities;
}

bool RenderingDeviceDriverMetal::is_composite_alpha_supported(CommandQueueID p_queue) const {
	// The CAMetalLayer.opaque property is configured according to this global setting.
	return OS::get_singleton()->is_layered_allowed();
}

size_t RenderingDeviceDriverMetal::get_texel_buffer_alignment_for_format(RDD::DataFormat p_format) const {
	return device->minimumLinearTextureAlignmentForPixelFormat(pixel_formats->getMTLPixelFormat(p_format));
}

size_t RenderingDeviceDriverMetal::get_texel_buffer_alignment_for_format(MTL::PixelFormat p_format) const {
	return device->minimumLinearTextureAlignmentForPixelFormat(p_format);
}

/******************/

RenderingDeviceDriverMetal::RenderingDeviceDriverMetal(RenderingContextDriverMetal *p_context_driver) :
		context_driver(p_context_driver) {
	DEV_ASSERT(p_context_driver != nullptr);
#if defined(IOS_ENABLED)
	MTL::Device *ctx_device = p_context_driver ? p_context_driver->get_metal_device() : nullptr;
	// SSOT tight-RAM iOS check shared with MetalHeapAllocator (<= 4.5 GiB).
	tight_4gb_ios = metal_is_tight_ios_device(ctx_device);
	if (tight_4gb_ios) {
		archive_max_bytes = ARCHIVE_MAX_BYTES_4GB_IOS;
		compute_archive_max_disk_bytes = ARCHIVE_MAX_BYTES_4GB_IOS;
	}
#endif
	if (String res = OS::get_singleton()->get_environment("GODOT_MTL_ARCHIVE_FAIL_ON_MISS"); res == "1") {
		archive_fail_on_miss = true;
	}
	if (archive_fail_on_miss) {
		pipeline_cache_mode = PipelineCacheMode::PERSIST;
	} else if (String cache_env = OS::get_singleton()->get_environment("ANGE_MTL_PIPELINE_CACHE"); cache_env == "0") {
		pipeline_cache_mode = PipelineCacheMode::DISABLED;
	} else if (cache_env == "persist") {
		pipeline_cache_mode = PipelineCacheMode::PERSIST;
	} else if (cache_env == "release_after_warmup") {
		pipeline_cache_mode = PipelineCacheMode::RELEASE_AFTER_WARMUP;
	} else {
		// Default interactive windowed Metal sessions (including 8 GB+ iOS) to PERSIST
		// so shipped AOT archives stay active across Hub -> 3D world transitions and world-load
		// PSOs persist to disk (bounded by ARCHIVE_MAX_DISK_BYTES / COMPUTE_ARCHIVE_MAX_DISK_BYTES).
		// Keep RELEASE_AFTER_WARMUP on tight 4 GB / 6 GB iOS devices (where keeping MTL::BinaryArchive
		// heaps resident across multi-wave VFX updates risks Jetsam) and on headless/automated `ange test` runs.
		bool is_automated_or_headless =
				!OS::get_singleton()->get_environment("ANGE_TEST_RESULTS_JSONL").is_empty() ||
				!OS::get_singleton()->get_environment("ANGE_TEST_MODE").is_empty();
		if (!is_automated_or_headless) {
			for (const String &arg : OS::get_singleton()->get_cmdline_args()) {
				if (arg == "--headless") {
					is_automated_or_headless = true;
					break;
				}
			}
		}
		if (!is_automated_or_headless) {
			for (const String &arg : OS::get_singleton()->get_cmdline_user_args()) {
				if (arg == "--test") {
					is_automated_or_headless = true;
					break;
				}
			}
		}
#if defined(IOS_ENABLED)
		pipeline_cache_mode = (tight_4gb_ios || is_automated_or_headless)
				? PipelineCacheMode::RELEASE_AFTER_WARMUP
				: PipelineCacheMode::PERSIST;
#else
		pipeline_cache_mode = is_automated_or_headless
				? PipelineCacheMode::RELEASE_AFTER_WARMUP
				: PipelineCacheMode::PERSIST;
#endif
	}

	if (String max_mb_env = OS::get_singleton()->get_environment("ANGE_MTL_PIPELINE_CACHE_MAX_MB"); !max_mb_env.is_empty()) {
		if (max_mb_env.is_valid_int()) {
			int64_t max_mb = max_mb_env.to_int();
			if (max_mb > 0 && static_cast<uint64_t>(max_mb) <= (UINT64_MAX / (1024ull * 1024ull))) {
				archive_max_bytes = static_cast<uint64_t>(max_mb) * 1024ull * 1024ull;
			} else {
				WARN_PRINT(vformat("ANGE_MTL_PIPELINE_CACHE_MAX_MB='%s' out of range; using default %s MiB.",
						max_mb_env, String::num_uint64(archive_max_bytes / (1024ull * 1024ull))));
			}
		} else {
			WARN_PRINT(vformat("ANGE_MTL_PIPELINE_CACHE_MAX_MB='%s' is not a valid integer; using default %s MiB.",
					max_mb_env, String::num_uint64(archive_max_bytes / (1024ull * 1024ull))));
		}
	}

	if (String warmup_env = OS::get_singleton()->get_environment("ANGE_MTL_ARCHIVE_WARMUP_MIN_FRAMES"); !warmup_env.is_empty() && warmup_env.is_valid_int()) {
		int64_t frames = warmup_env.to_int();
		if (frames >= 0 && frames <= UINT32_MAX) {
			archive_warmup_min_frames = static_cast<uint32_t>(frames);
		}
	}
	if (String idle_env = OS::get_singleton()->get_environment("ANGE_MTL_ARCHIVE_WARMUP_IDLE_FRAMES"); !idle_env.is_empty() && idle_env.is_valid_int()) {
		int64_t frames = idle_env.to_int();
		if (frames >= 0 && frames <= UINT32_MAX) {
			archive_warmup_idle_frames = static_cast<uint32_t>(frames);
		}
	}

	// Barriers is the default; "none" selects native hazard tracking.
	// Unrecognized values intentionally keep the default.
	if (String res = OS::get_singleton()->get_environment("GODOT_MTL_SYNC_MODE"); res == U"none") {
		sync_mode = HazardTracking;
	}

#if TARGET_OS_OSX
	if (String res = OS::get_singleton()->get_environment("GODOT_MTL_SHADER_LOAD_STRATEGY"); res == U"immediate") {
		_shader_load_strategy = ShaderLoadStrategy::IMMEDIATE;
	} else {
		_shader_load_strategy = ShaderLoadStrategy::LAZY;
	}
#else
	// Always use the lazy strategy on other OSs like iOS, tvOS, or visionOS.
	_shader_load_strategy = ShaderLoadStrategy::LAZY;
#endif
	_async_prewarm_group = dispatch_group_create();
#if TARGET_OS_OSX
	// Default OFF: offline xcrun -O3 render AIR cache produces different MTL::Function
	// hashes than Run 1's runtime MSL libraries, causing 100% MTLBinaryArchive misses on Run 2.
	// Explicit opt-in only via ANGE_MTL_RENDER_AIR_CACHE=1.
	render_air_cache_enabled = (OS::get_singleton()->get_environment("ANGE_MTL_RENDER_AIR_CACHE") == "1");
	_air_compile_group = dispatch_group_create();
#endif
}

RenderingDeviceDriverMetal::~RenderingDeviceDriverMetal() {
	_unregister_local_driver();
	archive_tearing_down.store(true, std::memory_order_release);
#if TARGET_OS_OSX
	if (_air_compile_group != nullptr) {
		dispatch_group_wait(_air_compile_group, DISPATCH_TIME_FOREVER);
		dispatch_release(_air_compile_group);
		_air_compile_group = nullptr;
	}
#endif
	{
		LocalVector<std::shared_ptr<MDLibrary>> dropped_prewarm;
		{
			MutexLock lock(_shader_cache_lock);
			dropped_prewarm.reserve(_prewarmed_libraries.size());
			for (KeyValue<SHA256Digest, std::shared_ptr<MDLibrary>> &kv : _prewarmed_libraries) {
				dropped_prewarm.push_back(std::move(kv.value));
			}
			_prewarmed_libraries.clear();
			_prewarmed_order.clear();
		}
		if (!dropped_prewarm.is_empty()) {
			NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			for (std::shared_ptr<MDLibrary> &lib : dropped_prewarm) {
				if (lib) {
					(void)lib->release_loaded_library();
				}
			}
			dropped_prewarm.clear();
		}
	}
	if (_async_prewarm_group != nullptr) {
		dispatch_group_wait(_async_prewarm_group, DISPATCH_TIME_FOREVER);
		dispatch_release(_async_prewarm_group);
		_async_prewarm_group = nullptr;
	}
	{
		MutexLock lock(pipeline_state_cache_mutex);
		{
			NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			render_pso_cache.clear();
			compute_pso_cache.clear();
			compute_pso_header_index.clear();
			failed_render_pso_keys.clear();
			failed_compute_pso_keys.clear();
			scatter_copy_pipeline_raw.store(nullptr, std::memory_order_release);
			scatter_copy_pipeline.reset();
			scatter_clear_small_pipeline_raw.store(nullptr, std::memory_order_release);
			scatter_clear_small_pipeline.reset();
			scatter_clear_bulk_pipeline_raw.store(nullptr, std::memory_order_release);
			scatter_clear_bulk_pipeline.reset();
			status_gather_reduce_pipeline_raw.store(nullptr, std::memory_order_release);
			status_gather_reduce_pipeline.reset();
			status_gather_reduce_batch_pipeline_raw.store(nullptr, std::memory_order_release);
			status_gather_reduce_batch_pipeline.reset();
			particles_external_guard_fused_batch_pipeline_raw.store(nullptr, std::memory_order_release);
			particles_external_guard_fused_batch_pipeline.reset();
		}
		compute_pso_keys_by_library.clear();
		failed_compute_pso_keys_by_library.clear();
		compute_shader_owners_by_library.clear();
	}
	_sweep_warm_lazy_libraries(0, true);
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		pipeline_cache_free();
		drain_completion_records();
	}
	{
		LocalVector<ShaderCacheEntry *> shader_entries;
		{
			MutexLock lock(_shader_cache_lock);
			shader_entries.reserve(_shader_cache.size());
			for (KeyValue<SHA256Digest, ShaderCacheEntry *> &kv : _shader_cache) {
				shader_entries.push_back(kv.value);
			}
			_shader_cache.clear();
		}
		{
			NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			for (uint32_t i = 0; i < shader_entries.size(); ++i) {
				memdelete(shader_entries[i]);
			}
		}
	}

	memdelete(shader_container_format);
	memdelete(pixel_formats);
	memdelete(device_properties);

	if (allocator != nullptr) {
		{
			NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
			_arg_buffer_arena.clear(allocator);
			allocator->free_buffer(copy_queue_buffer);

#ifdef DEBUG_ENABLED
			if (OS::get_singleton()->is_stdout_verbose()) {
				MetalAllocatorStats stats;
				allocator->get_stats(stats);
				const char *pool_names[MetalAllocatorStats::POOL_COUNT] = { "private", "shared", "shared_wc", "private_small", "shared_small", "shared_wc_small" };
				for (uint32_t i = 0; i < MetalAllocatorStats::POOL_COUNT; i++) {
					const MetalAllocatorStats::Pool &p = stats.pools[i];
					print_verbose(vformat("Metal allocator pool %s: %d blocks, %s reserved, %s used, %d live allocations, %d dedicated (%s).",
							pool_names[i], p.block_count, String::humanize_size(p.reserved_bytes), String::humanize_size(p.used_bytes),
							p.allocation_count, p.dedicated_count, String::humanize_size(p.dedicated_bytes)));
				}
			}
#endif

			memdelete(allocator);
			allocator = nullptr;
		}
	}
}

#pragma mark - Initialization

Error RenderingDeviceDriverMetal::_create_device() {
	device = context_driver->get_metal_device();

	MTL::CaptureManager *cap_mgr = MTL::CaptureManager::sharedCaptureManager();
#ifdef DEV_ENABLED
	_enable_debug_labels = true;
#else
	_enable_debug_labels = (OS::get_singleton() != nullptr &&
								   (OS::get_singleton()->get_environment("METAL_CAPTURE_ENABLED") == U"1" ||
										   OS::get_singleton()->get_environment("GODOT_MTL_DEBUG_LABELS") == U"1")) ||
			(cap_mgr != nullptr && (cap_mgr->isCapturing() || cap_mgr->supportsDestination(MTL::CaptureDestinationGPUTraceDocument)));
#endif

	device_scope = NS::TransferPtr(cap_mgr->newCaptureScope(device));
	device_scope->setLabel(MTLSTR("Godot Frame"));
	device_scope->beginScope(); // Allow Xcode to capture the first frame, if desired.

	return OK;
}

void RenderingDeviceDriverMetal::encode_imported_resources(MTL::RenderCommandEncoder *p_enc) {
	if (likely(imported_textures_count.load(std::memory_order_acquire) == 0u)) {
		return;
	}
	MutexLock lock(imported_textures_mutex);
	if (!imported_textures.is_empty()) {
		p_enc->useResources((const MTL::Resource *const *)imported_textures.ptr(), imported_textures.size(), MTL::ResourceUsageRead, MTL::RenderStageVertex | MTL::RenderStageFragment);
	}
}

void RenderingDeviceDriverMetal::encode_imported_resources(MTL::ComputeCommandEncoder *p_enc) {
	if (likely(imported_textures_count.load(std::memory_order_acquire) == 0u)) {
		return;
	}
	MutexLock lock(imported_textures_mutex);
	if (!imported_textures.is_empty()) {
		p_enc->useResources((const MTL::Resource *const *)imported_textures.ptr(), imported_textures.size(), MTL::ResourceUsageRead);
	}
}

void RenderingDeviceDriverMetal::_ensure_scatter_transfer_pipelines_initialized() {
	MutexLock lock(scatter_transfer_pipelines_mutex);
	if (scatter_transfer_pipelines_attempted.load(std::memory_order_relaxed)) {
		return;
	}
	struct MarkAttemptedOnExit {
		std::atomic<bool> &flag;
		~MarkAttemptedOnExit() { flag.store(true, std::memory_order_release); }
	} mark_attempted{ scatter_transfer_pipelines_attempted };
	if (device == nullptr || device_properties == nullptr || !device_properties->features.supports_gpu_address) {
		return;
	}
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	static constexpr const char *SCATTER_TRANSFER_MSL = R"(
#include <metal_stdlib>
using namespace metal;

struct ScatterCopyDesc {
	device const uchar *src;
	device uchar *dst;
	uint size_bytes;
	uint align_mode;
};

struct ScatterClearDesc {
	device uchar *dst;
	uint size_bytes;
	uint align16;
};

kernel void scatter_copy_batch(
		device const ScatterCopyDesc *descs [[buffer(0)]],
		constant uint &desc_count [[buffer(1)]],
		uint gid [[thread_position_in_grid]]) {
	if (gid >= desc_count) {
		return;
	}
	const ScatterCopyDesc d = descs[gid];
	const uint n = d.size_bytes;
	if (d.align_mode == 2u) {
		device const uint4 *s16 = reinterpret_cast<device const uint4 *>(d.src);
		device uint4 *d16 = reinterpret_cast<device uint4 *>(d.dst);
		const uint vecs = n >> 4;
		for (uint i = 0; i < vecs; ++i) {
			d16[i] = s16[i];
		}
	} else if (d.align_mode == 1u) {
		device const uint *s4 = reinterpret_cast<device const uint *>(d.src);
		device uint *d4 = reinterpret_cast<device uint *>(d.dst);
		const uint words = n >> 2;
		for (uint i = 0; i < words; ++i) {
			d4[i] = s4[i];
		}
	} else {
		device const uchar *sb = d.src;
		device uchar *db = d.dst;
		for (uint i = 0; i < n; ++i) {
			db[i] = sb[i];
		}
	}
}

kernel void scatter_clear_small(
		device const ScatterClearDesc *descs [[buffer(0)]],
		constant uint &desc_count [[buffer(1)]],
		uint gid [[thread_position_in_grid]]) {
	if (gid >= desc_count) {
		return;
	}
	const ScatterClearDesc d = descs[gid];
	const uint n = d.size_bytes;
	if (d.align16 != 0u) {
		device uint4 *d16 = reinterpret_cast<device uint4 *>(d.dst);
		const uint vecs = n >> 4;
		for (uint i = 0; i < vecs; ++i) {
			d16[i] = uint4(0u);
		}
		const uint tail_words = (n & 15u) >> 2;
		if (tail_words != 0u) {
			device uint *d4 = reinterpret_cast<device uint *>(d.dst) + (vecs << 2);
			for (uint i = 0; i < tail_words; ++i) {
				d4[i] = 0u;
			}
		}
	} else {
		device uint *d4 = reinterpret_cast<device uint *>(d.dst);
		const uint words = n >> 2;
		for (uint i = 0; i < words; ++i) {
			d4[i] = 0u;
		}
	}
}

kernel void scatter_clear_bulk(
		device const ScatterClearDesc *descs [[buffer(0)]],
		constant uint &desc_count [[buffer(1)]],
		uint tgid [[threadgroup_position_in_grid]],
		uint lid [[thread_position_in_threadgroup]]) {
	if (tgid >= desc_count) {
		return;
	}
	const ScatterClearDesc d = descs[tgid];
	const uint n = d.size_bytes;
	if (d.align16 != 0u) {
		device uint4 *d16 = reinterpret_cast<device uint4 *>(d.dst);
		const uint vec4_count = n >> 4;
		if (lid < vec4_count) {
			d16[lid] = uint4(0u);
		}
		const uint i1 = lid + 64u;
		if (i1 < vec4_count) {
			d16[i1] = uint4(0u);
		}
		const uint i2 = lid + 128u;
		if (i2 < vec4_count) {
			d16[i2] = uint4(0u);
		}
		const uint i3 = lid + 192u;
		if (i3 < vec4_count) {
			d16[i3] = uint4(0u);
		}
		const uint tail_words = (n & 15u) >> 2;
		if (lid < tail_words) {
			device uint *d4 = reinterpret_cast<device uint *>(d.dst);
			d4[(vec4_count << 2) + lid] = 0u;
		}
	} else {
		device uint *d4 = reinterpret_cast<device uint *>(d.dst);
		const uint words = n >> 2;
		for (uint i = lid; i < words; i += 64u) {
			d4[i] = 0u;
		}
	}
}
)";
	NS::Error *err = nullptr;
	NS::SharedPtr<MTL::CompileOptions> options = NS::TransferPtr(MTL::CompileOptions::alloc()->init());
	NS::SharedPtr<MTL::Library> lib = NS::TransferPtr(device->newLibrary(NS::String::string(SCATTER_TRANSFER_MSL, NS::UTF8StringEncoding), options.get(), &err));
	if (!lib) {
		return;
	}
	auto create_pso = [&](NS::String *p_fn_name) -> NS::SharedPtr<MTL::ComputePipelineState> {
		NS::SharedPtr<MTL::Function> fn = NS::TransferPtr(lib->newFunction(p_fn_name));
		if (!fn) {
			return {};
		}
		NS::Error *pso_err = nullptr;
		NS::SharedPtr<MTL::ComputePipelineState> pso = NS::TransferPtr(device->newComputePipelineState(fn.get(), &pso_err));
		if (!pso) {
			return {};
		}
		return pso;
	};
	if (NS::SharedPtr<MTL::ComputePipelineState> pso = create_pso(MTLSTR("scatter_copy_batch"))) {
		scatter_copy_pipeline = std::move(pso);
		scatter_copy_pipeline_raw.store(scatter_copy_pipeline.get(), std::memory_order_release);
	}
	if (NS::SharedPtr<MTL::ComputePipelineState> pso = create_pso(MTLSTR("scatter_clear_small"))) {
		scatter_clear_small_pipeline = std::move(pso);
		scatter_clear_small_pipeline_raw.store(scatter_clear_small_pipeline.get(), std::memory_order_release);
	}
	if (NS::SharedPtr<MTL::ComputePipelineState> pso = create_pso(MTLSTR("scatter_clear_bulk"))) {
		scatter_clear_bulk_pipeline = std::move(pso);
		scatter_clear_bulk_pipeline_raw.store(scatter_clear_bulk_pipeline.get(), std::memory_order_release);
	}
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_scatter_copy_pipeline() {
	if (unlikely(!scatter_transfer_pipelines_attempted.load(std::memory_order_acquire))) {
		_ensure_scatter_transfer_pipelines_initialized();
	}
	return scatter_copy_pipeline_raw.load(std::memory_order_acquire);
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_scatter_clear_small_pipeline() {
	if (unlikely(!scatter_transfer_pipelines_attempted.load(std::memory_order_acquire))) {
		_ensure_scatter_transfer_pipelines_initialized();
	}
	return scatter_clear_small_pipeline_raw.load(std::memory_order_acquire);
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_scatter_clear_bulk_pipeline() {
	if (unlikely(!scatter_transfer_pipelines_attempted.load(std::memory_order_acquire))) {
		_ensure_scatter_transfer_pipelines_initialized();
	}
	return scatter_clear_bulk_pipeline_raw.load(std::memory_order_acquire);
}

void RenderingDeviceDriverMetal::_ensure_status_gather_reduce_pipelines_initialized() {
	MutexLock lock(status_gather_reduce_pipeline_mutex);
	if (status_gather_reduce_pipeline_attempted.load(std::memory_order_relaxed)) {
		return;
	}
	struct MarkAttemptedOnExit {
		std::atomic<bool> &flag;
		~MarkAttemptedOnExit() { flag.store(true, std::memory_order_release); }
	} mark_attempted{ status_gather_reduce_pipeline_attempted };
	if (device == nullptr || device_properties == nullptr || !device_properties->features.supports_gpu_address) {
		return;
	}
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	static constexpr const char *STATUS_GATHER_REDUCE_MSL = R"(
#include <metal_stdlib>
using namespace metal;

struct StatusGatherDesc {
	device const uchar *src;
	uint dst_byte_offset;
	uint byte_size;
	uint flags;
	uint pad0;
};

struct StatusGatherHeaderParams {
	ulong wave_exec_seq;
	uint desc_count;
	uint fault_count;
	uint gate_count;
	uint count_count;
};

struct StatusGatherBatchWaveHeader {
	device uchar *dst_slot;
	ulong wave_exec_seq;
	uint desc_offset;
	uint desc_count;
	uint fault_count;
	uint gate_count;
	uint count_count;
	uint pad0;
};

struct StatusHeaderOut {
	uint magic;
	uint reserved0;
	ulong wave_exec_seq;
	uint fault_or_accumulator;
	uint fault_count;
	uint gate_count;
	uint count_count;
};

kernel void status_gather_reduce(
		device const StatusGatherDesc *descs [[buffer(0)]],
		device uchar *dst_slot [[buffer(1)]],
		constant StatusGatherHeaderParams &params [[buffer(2)]],
		uint tid [[thread_index_in_threadgroup]],
		uint tpg [[threads_per_threadgroup]]) {
	threadgroup uint tg_or[256];
	uint local_or = 0u;
	for (uint idx = tid; idx < params.desc_count; idx += tpg) {
		const StatusGatherDesc d = descs[idx];
		const uint n = d.byte_size;
		const bool or_fault = (d.flags & 1u) != 0u;
		const bool aligned4 = (d.flags & 2u) != 0u;
		if (aligned4) {
			device const uint *s4 = reinterpret_cast<device const uint *>(d.src);
			device uint *d4 = reinterpret_cast<device uint *>(dst_slot + d.dst_byte_offset);
			const uint words = n >> 2;
			for (uint w = 0u; w < words; ++w) {
				const uint v = s4[w];
				d4[w] = v;
				if (or_fault) {
					local_or |= v;
				}
			}
		} else {
			device const uchar *sb = d.src;
			device uchar *db = dst_slot + d.dst_byte_offset;
			for (uint b = 0u; b < n; ++b) {
				const uchar v = sb[b];
				db[b] = v;
				if (or_fault && v != 0u) {
					local_or |= 1u;
				}
			}
		}
	}
	tg_or[tid] = local_or;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	for (uint stride = tpg >> 1; stride > 0u; stride >>= 1) {
		if (tid < stride) {
			tg_or[tid] |= tg_or[tid + stride];
		}
		threadgroup_barrier(mem_flags::mem_threadgroup);
	}
	if (tid == 0u) {
		device StatusHeaderOut *hdr = reinterpret_cast<device StatusHeaderOut *>(dst_slot);
		hdr->magic = 0x41575331u;
		hdr->reserved0 = 0u;
		hdr->wave_exec_seq = params.wave_exec_seq;
		hdr->fault_or_accumulator = tg_or[0];
		hdr->fault_count = params.fault_count;
		hdr->gate_count = params.gate_count;
		hdr->count_count = params.count_count;
	}
}

kernel void status_gather_reduce_batch(
		device const StatusGatherBatchWaveHeader *waves [[buffer(0)]],
		device const StatusGatherDesc *descs [[buffer(1)]],
		constant uint &wave_count [[buffer(2)]],
		uint tgid [[threadgroup_position_in_grid]],
		uint tid [[thread_index_in_threadgroup]],
		uint tpg [[threads_per_threadgroup]]) {
	if (tgid >= wave_count) {
		return;
	}
	const StatusGatherBatchWaveHeader wh = waves[tgid];
	device uchar *dst_slot = wh.dst_slot;
	threadgroup uint tg_or[256];
	uint local_or = 0u;
	const uint base = wh.desc_offset;
	const uint cnt = wh.desc_count;
	for (uint i = tid; i < cnt; i += tpg) {
		const StatusGatherDesc d = descs[base + i];
		const uint n = d.byte_size;
		const bool or_fault = (d.flags & 1u) != 0u;
		const bool aligned4 = (d.flags & 2u) != 0u;
		if (aligned4) {
			device const uint *s4 = reinterpret_cast<device const uint *>(d.src);
			device uint *d4 = reinterpret_cast<device uint *>(dst_slot + d.dst_byte_offset);
			const uint words = n >> 2;
			for (uint w = 0u; w < words; ++w) {
				const uint v = s4[w];
				d4[w] = v;
				if (or_fault) {
					local_or |= v;
				}
			}
		} else {
			device const uchar *sb = d.src;
			device uchar *db = dst_slot + d.dst_byte_offset;
			for (uint b = 0u; b < n; ++b) {
				const uchar v = sb[b];
				db[b] = v;
				if (or_fault && v != 0u) {
					local_or |= 1u;
				}
			}
		}
	}
	tg_or[tid] = local_or;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	for (uint stride = tpg >> 1; stride > 0u; stride >>= 1) {
		if (tid < stride) {
			tg_or[tid] |= tg_or[tid + stride];
		}
		threadgroup_barrier(mem_flags::mem_threadgroup);
	}
	if (tid == 0u) {
		device StatusHeaderOut *hdr = reinterpret_cast<device StatusHeaderOut *>(dst_slot);
		hdr->magic = 0x41575331u;
		hdr->reserved0 = 0u;
		hdr->wave_exec_seq = wh.wave_exec_seq;
		hdr->fault_or_accumulator = tg_or[0];
		hdr->fault_count = wh.fault_count;
		hdr->gate_count = wh.gate_count;
		hdr->count_count = wh.count_count;
	}
}
)";
	NS::Error *err = nullptr;
	NS::SharedPtr<MTL::CompileOptions> options = NS::TransferPtr(MTL::CompileOptions::alloc()->init());
	NS::SharedPtr<MTL::Library> lib = NS::TransferPtr(device->newLibrary(NS::String::string(STATUS_GATHER_REDUCE_MSL, NS::UTF8StringEncoding), options.get(), &err));
	if (!lib) {
		return;
	}
	auto create_pso = [&](NS::String *p_fn_name) -> NS::SharedPtr<MTL::ComputePipelineState> {
		NS::SharedPtr<MTL::Function> fn = NS::TransferPtr(lib->newFunction(p_fn_name));
		if (!fn) {
			return {};
		}
		NS::Error *pso_err = nullptr;
		NS::SharedPtr<MTL::ComputePipelineState> pso = NS::TransferPtr(device->newComputePipelineState(fn.get(), &pso_err));
		if (!pso) {
			return {};
		}
		return pso;
	};
	if (NS::SharedPtr<MTL::ComputePipelineState> pso = create_pso(MTLSTR("status_gather_reduce"))) {
		status_gather_reduce_pipeline = std::move(pso);
		status_gather_reduce_pipeline_raw.store(status_gather_reduce_pipeline.get(), std::memory_order_release);
	}
	if (NS::SharedPtr<MTL::ComputePipelineState> pso = create_pso(MTLSTR("status_gather_reduce_batch"))) {
		status_gather_reduce_batch_pipeline = std::move(pso);
		status_gather_reduce_batch_pipeline_raw.store(status_gather_reduce_batch_pipeline.get(), std::memory_order_release);
	}
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_status_gather_reduce_pipeline() {
	if (unlikely(!status_gather_reduce_pipeline_attempted.load(std::memory_order_acquire))) {
		_ensure_status_gather_reduce_pipelines_initialized();
	}
	return status_gather_reduce_pipeline_raw.load(std::memory_order_acquire);
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_status_gather_reduce_batch_pipeline() {
	if (unlikely(!status_gather_reduce_pipeline_attempted.load(std::memory_order_acquire))) {
		_ensure_status_gather_reduce_pipelines_initialized();
	}
	return status_gather_reduce_batch_pipeline_raw.load(std::memory_order_acquire);
}

void RenderingDeviceDriverMetal::_ensure_particles_external_guard_fused_batch_pipeline_initialized() {
	MutexLock lock(particles_external_guard_fused_batch_pipeline_mutex);
	if (particles_external_guard_fused_batch_pipeline_attempted.load(std::memory_order_relaxed)) {
		return;
	}
	struct MarkAttemptedOnExit {
		std::atomic<bool> &flag;
		~MarkAttemptedOnExit() { flag.store(true, std::memory_order_release); }
	} mark_attempted{ particles_external_guard_fused_batch_pipeline_attempted };
	if (device == nullptr || device_properties == nullptr || !device_properties->features.supports_gpu_address) {
		return;
	}
	NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
	static constexpr const char *PARTICLES_EXTERNAL_GUARD_FUSED_BATCH_MSL = R"(
#include <metal_stdlib>
using namespace metal;

constant uint FLAG_INDEXED144 = 1u << 0;
constant uint FLAG_INSTANCE64 = 1u << 1;
constant uint FLAG_MODE_EMPTY = 1u << 2;
constant uint FLAG_MOTION_DISABLED = 1u << 3;
constant uint FLAG_AUX_PARAMS_ENABLED = 1u << 4;

constant uint EXTERNAL_MAX_SURFACES = 2048u;
constant uint SOURCE_FAULT = 1u;
constant uint COUNT_FAULT = 2u;
constant uint META_FAULT = 4u;
constant uint NUMERIC_FAULT = 16u;
constant uint MAX_MESH_VARIANTS = 8u;
constant uint MESH_FIRST_OFFSET = 16u;
constant uint MESH_COUNT_OFFSET = 24u;
constant uint INDICES_PER_SEGMENT = 6u;
constant uint SOFT_BOUNDS_CULL_FLAG = 1u;

struct GuardFusedDesc {
	device const uint *output_meta;
	device const uint *source_count;
	device const uint *source_gate0;
	device const uint *source_gate1;
	device const uint *source_gate2;
	device const uint *source_gate3;
	device const uchar *proof;
	device uint *scratch;
	device uint *status;
	device uint *commands;
	uint output_meta_words;
	uint source_count_words;
	uint source_gate0_words;
	uint source_gate1_words;
	uint source_gate2_words;
	uint source_gate3_words;
	uint proof_surfaces_len;
	uint scratch_words;
	uint status_words;
	uint commands_words;
	uint capacity;
	uint sequence_low;
	uint sequence_high;
	uint surface_count;
	uint flags;
	uint reserved;
};

struct ProofHeader {
	float4 current_decl_min;
	float4 current_decl_max;
	float4 previous_decl_min;
	float4 previous_decl_max;
	float4 cull_min;
	float4 cull_max;
	float4 current_host_inverse_rows[3];
	float4 previous_host_inverse_rows[3];
	uint4 source_accessor;
	uint4 source_gate_words;
	uint4 options;
};

struct SurfaceProof {
	float4 current_mesh_min;
	float4 current_mesh_max;
	float4 current_displacement_min;
	float4 current_displacement_max;
	float4 previous_mesh_min;
	float4 previous_mesh_max;
	float4 previous_displacement_min;
	float4 previous_displacement_max;
	uint4 command;
};

struct RibbonSurfaceProof {
	float4 current_displacement_min;
	float4 current_displacement_max;
	float4 previous_displacement_min;
	float4 previous_displacement_max;
	uint4 command;
};

static_assert(sizeof(GuardFusedDesc) == 144, "GuardFusedDesc must be 144 bytes");
static_assert(sizeof(ProofHeader) == 240, "ProofHeader must be 240 bytes");
static_assert(sizeof(SurfaceProof) == 144, "SurfaceProof must be 144 bytes");
static_assert(sizeof(RibbonSurfaceProof) == 80, "RibbonSurfaceProof must be 80 bytes");

static inline uint finite_vec3_bad(float3 v) {
	uint3 m = uint3(as_type<uint>(v.x), as_type<uint>(v.y), as_type<uint>(v.z)) & uint3(0x7fffffffu);
	return uint(!all(m < uint3(0x7f800000u))) | uint(!all((m - uint3(1u)) >= uint3(0x007fffffu)));
}

static inline uint finite_vec4_bad(float4 v) {
	uint4 m = as_type<uint4>(v) & uint4(0x7fffffffu);
	return uint(!all(m < uint4(0x7f800000u))) | uint(!all((m - uint4(1u)) >= uint4(0x007fffffu)));
}

static inline uint bounds_shape_bad(float4 lower, float4 upper, bool strict) {
	uint cmp_bad = strict ? uint(!all(lower.xyz < upper.xyz)) : uint(!all(lower.xyz <= upper.xyz));
	return finite_vec3_bad(lower.xyz) | finite_vec3_bad(upper.xyz) |
			uint((as_type<uint>(lower.w) | as_type<uint>(upper.w)) != 0u) | cmp_bad;
}

kernel void particles_external_guard_fused_batch(
		device const GuardFusedDesc *descs [[buffer(0)]],
		constant uint &desc_count [[buffer(1)]],
		uint idx [[thread_position_in_grid]]) {
	if (idx >= desc_count) {
		return;
	}
	const GuardFusedDesc d = descs[idx];
	if (d.scratch_words < 16u || d.status_words < 8u) {
		return;
	}

	const bool is_indexed144 = (d.flags & FLAG_INDEXED144) != 0u;
	const bool is_instance64 = (d.flags & FLAG_INSTANCE64) != 0u;
	const bool mode_empty = (d.flags & FLAG_MODE_EMPTY) != 0u;
	const bool motion_disabled = (d.flags & FLAG_MOTION_DISABLED) != 0u;
	const bool aux_enabled = (d.flags & FLAG_AUX_PARAMS_ENABLED) != 0u;

	device uint *scratch = d.scratch;
	device uint *status = d.status;
	device uint *commands = d.commands;
	device const ProofHeader *proof_hdr = reinterpret_cast<device const ProofHeader *>(d.proof);

	for (uint i = 0u; i < 16u; ++i) {
		scratch[i] = 0u;
	}
	scratch[9] = 0xffffffffu;
	scratch[11] = d.surface_count;

	const uint4 source_accessor = proof_hdr->source_accessor;
	const uint4 source_gate_words = proof_hdr->source_gate_words;
	const uint4 options = proof_hdr->options;
	const uint mesh_variant_count = is_indexed144 ? 0u : options.z;

	if (!is_indexed144) {
		scratch[12] = mesh_variant_count;
		if (d.scratch_words >= 32u) {
			for (uint m = 0u; m < MAX_MESH_VARIANTS; ++m) {
				scratch[MESH_FIRST_OFFSET + m] = 0xffffffffu;
				scratch[MESH_COUNT_OFFSET + m] = 0u;
			}
		}
	}

	const bool valid_surface_span = (uint(d.surface_count > 0u) &
			uint(d.surface_count <= EXTERNAL_MAX_SURFACES) &
			uint(d.surface_count <= d.commands_words / 5u) &
			uint(d.surface_count <= d.proof_surfaces_len)) != 0u;

	uint initial_fault = 0u;
	if (mode_empty && d.capacity != 0u) {
		initial_fault |= COUNT_FAULT;
	}
	const uint max_capacity = is_indexed144 ? (1u << 18u) : (1u << 20u);
	if (!valid_surface_span || d.capacity > max_capacity) {
		initial_fault |= META_FAULT;
	}

	const uint expected_profile = is_indexed144 ? 2u : (is_instance64 ? 6u : 1u);
	uint meta0 = 0u;
	if (d.output_meta_words < 8u) {
		initial_fault |= META_FAULT;
	} else {
		device const uint *output_meta = d.output_meta;
		const uint m0 = output_meta[0];
		const uint m1 = output_meta[1];
		const uint m2 = output_meta[2];
		const uint m3 = output_meta[3];
		const uint m4 = output_meta[4];
		const uint m5 = output_meta[5];
		const uint m6 = output_meta[6];
		const uint m7 = output_meta[7];
		scratch[0] = m0;
		scratch[1] = m1;
		scratch[2] = m2;
		scratch[3] = m3;
		scratch[4] = m4;
		scratch[5] = m5;
		scratch[6] = m6;
		scratch[7] = m7;
		meta0 = m0;
		if (m3 != 0u) {
			initial_fault |= SOURCE_FAULT;
		}
		if ((uint(m0 > d.capacity) | uint(m4 != d.capacity)) != 0u) {
			initial_fault |= COUNT_FAULT;
		}
		if ((m1 | m2 | (m5 ^ expected_profile) | (m6 ^ d.sequence_low) | (m7 ^ d.sequence_high)) != 0u) {
			initial_fault |= META_FAULT;
		}
	}

	if (source_accessor.x >= d.source_count_words) {
		initial_fault |= SOURCE_FAULT;
	} else if (d.source_count[source_accessor.x] != meta0) {
		initial_fault |= COUNT_FAULT;
	}

	if (source_gate_words.x >= d.source_gate0_words) {
		initial_fault |= SOURCE_FAULT;
	} else if (d.source_gate0[source_gate_words.x] != 0u) {
		initial_fault |= SOURCE_FAULT;
	}
	if (source_gate_words.y >= d.source_gate1_words) {
		initial_fault |= SOURCE_FAULT;
	} else if (d.source_gate1[source_gate_words.y] != 0u) {
		initial_fault |= SOURCE_FAULT;
	}
	if (source_gate_words.z >= d.source_gate2_words) {
		initial_fault |= SOURCE_FAULT;
	} else if (d.source_gate2[source_gate_words.z] != 0u) {
		initial_fault |= SOURCE_FAULT;
	}
	if (source_gate_words.w >= d.source_gate3_words) {
		initial_fault |= SOURCE_FAULT;
	} else if (d.source_gate3[source_gate_words.w] != 0u) {
		initial_fault |= SOURCE_FAULT;
	}

	const bool check_prev = is_indexed144 ? (options.x == 1u) : (options.x != 0u);

	uint profile_bad;
	if (is_indexed144) {
		profile_bad = options.y | options.z;
	} else {
		const uint aux_bad = uint(aux_enabled ? (options.y != 1u) : (options.y != 0u));
		const uint multi_mesh_bad = uint(mesh_variant_count != 0u) &
				(uint(is_instance64) | uint(mesh_variant_count < 2u) | uint(mesh_variant_count > MAX_MESH_VARIANTS) |
						uint(d.surface_count < mesh_variant_count) | uint(d.scratch_words < 32u));
		profile_bad = aux_bad | uint(options.y > 1u) | multi_mesh_bad;
	}

	const uint hdr_bad = (uint(motion_disabled) & uint(options.x != 0u)) |
			source_accessor.y | source_accessor.z |
			uint(source_accessor.w < 1u) | uint(source_accessor.w > 2u) |
			uint(options.x > 1u) | profile_bad | (options.w & ~SOFT_BOUNDS_CULL_FLAG) |
			bounds_shape_bad(proof_hdr->current_decl_min, proof_hdr->current_decl_max, true) |
			(check_prev ? bounds_shape_bad(proof_hdr->previous_decl_min, proof_hdr->previous_decl_max, true) : 0u) |
			bounds_shape_bad(proof_hdr->cull_min, proof_hdr->cull_max, true);
	if (hdr_bad != 0u) {
		initial_fault |= META_FAULT;
	}

	uint inv_bad = 0u;
	for (uint row = 0u; row < 3u; ++row) {
		inv_bad |= finite_vec4_bad(proof_hdr->current_host_inverse_rows[row]);
		if (check_prev) {
			inv_bad |= finite_vec4_bad(proof_hdr->previous_host_inverse_rows[row]);
		}
	}
	if (inv_bad != 0u) {
		initial_fault |= NUMERIC_FAULT;
	}

	const uint surf_loop_count = min(min(d.surface_count, EXTERNAL_MAX_SURFACES), d.proof_surfaces_len);
	if (is_indexed144) {
		device const RibbonSurfaceProof *surfaces = reinterpret_cast<device const RibbonSurfaceProof *>(d.proof + 240u);
		for (uint i = 0u; i < surf_loop_count; ++i) {
			const RibbonSurfaceProof bound = surfaces[i];
			const uint bad = bounds_shape_bad(bound.current_displacement_min, bound.current_displacement_max, false) |
					(check_prev ? bounds_shape_bad(bound.previous_displacement_min, bound.previous_displacement_max, false) : 0u) |
					(bound.command.x ^ 1u) | (bound.command.y ^ INDICES_PER_SEGMENT) | bound.command.z | bound.command.w;
			if (bad != 0u) {
				initial_fault |= META_FAULT;
			}
		}
	} else {
		device const SurfaceProof *surfaces = reinterpret_cast<device const SurfaceProof *>(d.proof + 240u);
		uint surface_mesh_mask = 0u;
		for (uint i = 0u; i < surf_loop_count; ++i) {
			const SurfaceProof bound = surfaces[i];
			const uint invalid_mesh_index = mesh_variant_count != 0u ? uint(bound.command.z >= mesh_variant_count) : uint(bound.command.z != 0u);
			const uint bad = bounds_shape_bad(bound.current_mesh_min, bound.current_mesh_max, false) |
					(check_prev ? bounds_shape_bad(bound.previous_mesh_min, bound.previous_mesh_max, false) : 0u) |
					bounds_shape_bad(bound.current_displacement_min, bound.current_displacement_max, false) |
					(check_prev ? bounds_shape_bad(bound.previous_displacement_min, bound.previous_displacement_max, false) : 0u) |
					uint(bound.command.x > 1u) | uint(bound.command.y == 0u) | invalid_mesh_index | bound.command.w;
			if (bad != 0u) {
				initial_fault |= META_FAULT;
			} else if (mesh_variant_count != 0u && mesh_variant_count <= MAX_MESH_VARIANTS) {
				surface_mesh_mask |= (1u << bound.command.z);
			}
		}
		if (mesh_variant_count >= 2u && mesh_variant_count <= MAX_MESH_VARIANTS &&
				surface_mesh_mask != ((1u << mesh_variant_count) - 1u)) {
			initial_fault |= META_FAULT;
		}
	}

	scratch[10] = initial_fault;
	uint fault_bits = initial_fault;
	uint fault_ordinal = (initial_fault != 0u) ? 0u : 0xffffffffu;

	if (!valid_surface_span || (!is_indexed144 && mesh_variant_count != 0u && d.scratch_words < 32u)) {
		fault_bits |= META_FAULT;
		fault_ordinal = 0u;
	}
	if (!is_indexed144 && fault_bits == 0u && mesh_variant_count != 0u && meta0 != 0u) {
		uint total_mesh_count = 0u;
		uint expected_next = 0u;
		for (uint m = 0u; m < mesh_variant_count; ++m) {
			const uint m_cnt = scratch[MESH_COUNT_OFFSET + m];
			const uint m_first = scratch[MESH_FIRST_OFFSET + m];
			if (m_cnt > 0u) {
				if (m_first != expected_next || m_cnt > meta0 - expected_next) {
					fault_bits |= META_FAULT;
					fault_ordinal = 0u;
					break;
				}
				expected_next += m_cnt;
			}
			total_mesh_count += m_cnt;
		}
		if (total_mesh_count != meta0) {
			fault_bits |= META_FAULT;
			fault_ordinal = 0u;
		}
	}

	scratch[8] = fault_bits;
	scratch[9] = fault_ordinal;

	status[0] = fault_bits;
	status[1] = (fault_bits == 0u) ? meta0 : 0u;
	status[2] = 0u;
	status[3] = 0u;
	status[4] = d.sequence_low;
	status[5] = d.sequence_high;
	status[6] = is_indexed144 ? 2u : 1u;
	status[7] = 0u;

	const uint clear_words = min(EXTERNAL_MAX_SURFACES * 5u, d.commands_words);
	for (uint i = 0u; i < clear_words; ++i) {
		commands[i] = 0u;
	}

	if (fault_bits == 0u && meta0 != 0u) {
		if (is_indexed144) {
			for (uint i = 0u; i < d.surface_count; ++i) {
				commands[i * 5u + 0u] = meta0 * INDICES_PER_SEGMENT;
				commands[i * 5u + 1u] = 1u;
				commands[i * 5u + 2u] = 0u;
				commands[i * 5u + 3u] = 0u;
				commands[i * 5u + 4u] = 0u;
			}
		} else {
			device const SurfaceProof *surfaces = reinterpret_cast<device const SurfaceProof *>(d.proof + 240u);
			for (uint i = 0u; i < d.surface_count; ++i) {
				const uint4 cmd = surfaces[i].command;
				const uint m = cmd.z;
				const uint cnt = (mesh_variant_count != 0u) ? scratch[MESH_COUNT_OFFSET + m] : meta0;
				const uint first = (mesh_variant_count != 0u) ? scratch[MESH_FIRST_OFFSET + m] : 0u;
				if (cnt > 0u) {
					commands[i * 5u] = cmd.y;
					commands[i * 5u + 1u] = cnt;
					if (cmd.x != 0u) {
						commands[i * 5u + 4u] = first;
					} else {
						commands[i * 5u + 3u] = first;
					}
				}
			}
		}
	}
}
)";
	NS::Error *err = nullptr;
	// Disable fast-math so IEEE-754 NaN/Inf/subnormal and ordered bounds checks match Vulkan bit-for-bit.
	NS::SharedPtr<MTL::CompileOptions> options = make_shader_compile_options(device_properties->features.msl_target_version, false, false, true);
	NS::SharedPtr<MTL::Library> lib = NS::TransferPtr(device->newLibrary(NS::String::string(PARTICLES_EXTERNAL_GUARD_FUSED_BATCH_MSL, NS::UTF8StringEncoding), options.get(), &err));
	if (!lib) {
		return;
	}
	NS::SharedPtr<MTL::Function> fn = NS::TransferPtr(lib->newFunction(MTLSTR("particles_external_guard_fused_batch")));
	if (!fn) {
		return;
	}
	NS::Error *pso_err = nullptr;
	NS::SharedPtr<MTL::ComputePipelineState> pso = NS::TransferPtr(device->newComputePipelineState(fn.get(), &pso_err));
	if (!pso) {
		return;
	}
	particles_external_guard_fused_batch_pipeline = std::move(pso);
	particles_external_guard_fused_batch_pipeline_raw.store(particles_external_guard_fused_batch_pipeline.get(), std::memory_order_release);
}

MTL::ComputePipelineState *RenderingDeviceDriverMetal::get_particles_external_guard_fused_batch_pipeline() {
	if (unlikely(!particles_external_guard_fused_batch_pipeline_attempted.load(std::memory_order_acquire))) {
		_ensure_particles_external_guard_fused_batch_pipeline_initialized();
	}
	return particles_external_guard_fused_batch_pipeline_raw.load(std::memory_order_acquire);
}

void RenderingDeviceDriverMetal::_check_capabilities() {
	capabilities.device_family = DEVICE_METAL;
	capabilities.fragment_stores_and_atomics = true;
	parse_msl_version(device_properties->features.msl_target_version, capabilities.version_major, capabilities.version_minor);
}

API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0))
static MetalDeviceProfile device_profile_from_properties(MetalDeviceProperties *p_device_properties) {
	using DP = MetalDeviceProfile;
	NS::OperatingSystemVersion os_version = NS::ProcessInfo::processInfo()->operatingSystemVersion();
	MetalDeviceProfile res;
	res.min_os_version = MinOsVersion(os_version.majorVersion, os_version.minorVersion, os_version.patchVersion);
#if TARGET_OS_OSX
	res.platform = DP::Platform::macOS;
#elif TARGET_OS_IPHONE
	res.platform = DP::Platform::iOS;
#elif TARGET_OS_VISION
	res.platform = DP::Platform::visionOS;
#else
#error "Unsupported Apple platform"
#endif
	res.features = {
		.msl_version = p_device_properties->features.msl_target_version,
		.use_argument_buffers = p_device_properties->features.argument_buffers_enabled(),
		.simdPermute = p_device_properties->features.simdPermute,
	};

	// highestFamily will only be set to an Apple GPU family
	switch (p_device_properties->features.highestFamily) {
		case MTL::GPUFamilyApple1:
			res.gpu = DP::GPU::Apple1;
			break;
		case MTL::GPUFamilyApple2:
			res.gpu = DP::GPU::Apple2;
			break;
		case MTL::GPUFamilyApple3:
			res.gpu = DP::GPU::Apple3;
			break;
		case MTL::GPUFamilyApple4:
			res.gpu = DP::GPU::Apple4;
			break;
		case MTL::GPUFamilyApple5:
			res.gpu = DP::GPU::Apple5;
			break;
		case MTL::GPUFamilyApple6:
			res.gpu = DP::GPU::Apple6;
			break;
		case MTL::GPUFamilyApple7:
			res.gpu = DP::GPU::Apple7;
			break;
		case MTL::GPUFamilyApple8:
			res.gpu = DP::GPU::Apple8;
			break;
		case MTL::GPUFamilyApple9:
			res.gpu = DP::GPU::Apple9;
			break;
		default: {
			// Programming error if the default case is hit.
			CRASH_NOW_MSG("Unsupported GPU family");
		} break;
	}

	return res;
}

Error RenderingDeviceDriverMetal::_initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	context_device = context_driver->device_get(p_device_index);
	Error err = _create_device();
	ERR_FAIL_COND_V(err, ERR_CANT_CREATE);

	// Must be resolved before the allocator is created, so use_heaps sees the
	// final sync_mode.
	_resolve_sync_mode();

	// Must be created before _copy_queue_initialize(), which sources its scratch
	// buffer from the allocator. Barriers mode implies heap suballocation:
	// on Metal 3 it is the residency mechanism (useHeaps), and Metal 4 always
	// runs barriers.
	bool use_heaps = sync_mode == Barriers;
	allocator = MetalAllocator::create(device, use_heaps, is_local_rendering_device());
	if (use_heaps) {
		print_verbose("Metal: heap suballocation enabled.");
	}

	device_properties = memnew(MetalDeviceProperties(device));
	_arg_buffer_arena.min_align = MAX(64u, (uint32_t)device_properties->limits.minUniformBufferOffsetAlignment);
#if defined(IOS_ENABLED)
	_arg_buffer_arena.chunk_size = tight_4gb_ios ? MDArgBufferArena::IOS_4GB_CHUNK_SIZE : MDArgBufferArena::IOS_CHUNK_SIZE;
#elif defined(APPLE_EMBEDDED_ENABLED)
	_arg_buffer_arena.chunk_size = MDArgBufferArena::IOS_CHUNK_SIZE;
#else
	_arg_buffer_arena.chunk_size = MDArgBufferArena::DEFAULT_CHUNK_SIZE;
#endif
	pixel_formats = memnew(PixelFormats(device, device_properties->features));
	device_profile = device_profile_from_properties(device_properties);
	resource_cache = std::make_unique<MDResourceCache>(device, *pixel_formats, device_properties->limits.maxPerStageBufferCount);
	// Only the offline cache producer invokes the export toolchain.
	const bool bake = OS::get_singleton()->get_environment("ANGE_MTL_PIPELINE_CACHE") == "bake";
	shader_container_format = memnew(RenderingShaderContainerFormatMetal(&device_profile, bake));

	_check_capabilities();

	err = _copy_queue_initialize();
	ERR_FAIL_COND_V(err, ERR_CANT_CREATE);

	_frame_count = p_frame_count;

	// Set the pipeline cache ID based on the Metal version.
	pipeline_cache_id = "metal-driver-" + get_api_version();

	if (device_properties->features.layeredRendering) {
		multiview_capabilities.is_supported = true;
		multiview_capabilities.max_view_count = device_properties->limits.maxViewports;
		// NOTE: I'm not sure what the limit is as I don't see it referenced anywhere
		multiview_capabilities.max_instance_count = UINT32_MAX;

		print_verbose("- Metal multiview supported:");
		print_verbose("  max view count: " + itos(multiview_capabilities.max_view_count));
		print_verbose("  max instances: " + itos(multiview_capabilities.max_instance_count));
	} else {
		print_verbose("- Metal multiview not supported");
	}

	// The Metal renderer requires Apple4 family. This is 2017 era A11 chips and newer.
	if (device_properties->features.highestFamily < MTL::GPUFamilyApple4) {
		String error_string = vformat("Your Apple GPU does not support the following features, which are required to use Metal-based renderers in Godot:\n\n");
		if (!device_properties->features.imageCubeArray) {
			error_string += "- No support for image cube arrays.\n";
		}

#if defined(APPLE_EMBEDDED_ENABLED)
		// Apple Embedded platforms exports currently don't exit themselves when this method returns `ERR_CANT_CREATE`.
		OS::get_singleton()->alert(error_string + "\nClick OK to exit (black screen will be visible).");
#else
		OS::get_singleton()->alert(error_string + "\nClick OK to exit.");
#endif

		return ERR_CANT_CREATE;
	}

	if (is_local_rendering_device()) {
		_register_local_driver();
	}
	// Scatter-copy and status-gather compute pipelines are compiled lazily on first
	// copy_buffer_batch() / wave_status_gather() call (thread-safe double-checked init)
	// so zero-particle cold boots avoid eager MSL compilation and compiler heap growth.

	return OK;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverMetal::get_shader_container_format() const {
	return *shader_container_format;
}

#ifdef TESTS_ENABLED
bool RenderingDeviceDriverMetal::test_failed_pso_negative_cache_and_library_errors(String &r_error) {
	RenderingContextDriverMetal context;
	if (context.initialize() != OK) {
		// Headless/no-GPU environments without a Metal device cannot run Metal driver tests.
		return true;
	}
	RenderingDeviceDriver *base_driver = context.driver_create();
	if (base_driver == nullptr) {
		r_error = "Failed to create RenderingDeviceDriverMetal";
		return false;
	}
	DEFER([&]() {
		context.driver_free(base_driver);
	});
	RenderingDeviceDriverMetal *driver = static_cast<RenderingDeviceDriverMetal *>(base_driver);
	if (driver->initialize(0, 2) != OK) {
		r_error = "Failed to initialize RenderingDeviceDriverMetal";
		return false;
	}

	// 1. Render PSO negative cache: record, lookup, bounded cap, and eviction.
	RenderPipelineCacheKey rkey_a;
	rkey_a.shader_id = 0x1001;
	rkey_a.vertex_format_id = 0x2001;
	rkey_a.cached_hash = 0xA1A1A1A1u;
	RenderPipelineCacheKey rkey_b;
	rkey_b.shader_id = 0x1002;
	rkey_b.vertex_format_id = 0x2002;
	rkey_b.cached_hash = 0xB2B2B2B2u;

	driver->_record_failed_render_pso(rkey_a);
	driver->_record_failed_render_pso(rkey_b);
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		if (!driver->failed_render_pso_keys.has(rkey_a) || !driver->failed_render_pso_keys.has(rkey_b)) {
			r_error = "failed_render_pso_keys missing recorded keys";
			return false;
		}
	}

	// Bounded cap prevents unbounded growth beyond MAX_FAILED_PSO_CACHE_ENTRIES.
	for (uint32_t i = 0; i < MAX_FAILED_PSO_CACHE_ENTRIES + 8; ++i) {
		RenderPipelineCacheKey k;
		k.shader_id = 0x10000ull + i;
		k.cached_hash = hash_fmix32(i + 1u);
		driver->_record_failed_render_pso(k);
	}
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		if (driver->failed_render_pso_keys.size() > MAX_FAILED_PSO_CACHE_ENTRIES) {
			r_error = "failed_render_pso_keys exceeded MAX_FAILED_PSO_CACHE_ENTRIES";
			return false;
		}
		driver->failed_render_pso_keys.clear();
	}

	// 2. Compute PSO negative cache: record, library-scoped eviction, erase-on-success, and bounded cap.
	SHA256Digest lib_digest = {};
	lib_digest.data[0] = 0x42;
	ComputePipelineCacheKey ckey;
	ckey.library_key = lib_digest;
	ckey.cached_hash = 0xC3C3C3C3u;
	driver->_record_failed_compute_pso(ckey);
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		if (!driver->failed_compute_pso_keys.has(ckey) || !driver->failed_compute_pso_keys_by_library.has(lib_digest)) {
			r_error = "failed_compute_pso_keys missing recorded key";
			return false;
		}
	}
	driver->evict_compute_pso_for_library(lib_digest);
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		if (driver->failed_compute_pso_keys.has(ckey) || driver->failed_compute_pso_keys_by_library.has(lib_digest)) {
			r_error = "evict_compute_pso_for_library failed to clear negative cache entries";
			return false;
		}
	}
	driver->_record_failed_compute_pso(ckey);
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		driver->_erase_failed_compute_pso_locked(ckey);
		if (driver->failed_compute_pso_keys.has(ckey) || driver->failed_compute_pso_keys_by_library.has(lib_digest)) {
			r_error = "_erase_failed_compute_pso_locked failed to clear entry";
			return false;
		}
	}
	for (uint32_t i = 0; i < MAX_FAILED_PSO_CACHE_ENTRIES + 8; ++i) {
		ComputePipelineCacheKey k;
		k.library_key.data[0] = static_cast<uint8_t>(i & 0xFFu);
		k.library_key.data[1] = static_cast<uint8_t>((i >> 8) & 0xFFu);
		k.cached_hash = hash_fmix32(0x50000u + i);
		driver->_record_failed_compute_pso(k);
	}
	{
		MutexLock lock(driver->pipeline_state_cache_mutex);
		if (driver->failed_compute_pso_keys.size() > MAX_FAILED_PSO_CACHE_ENTRIES) {
			r_error = "failed_compute_pso_keys exceeded MAX_FAILED_PSO_CACHE_ENTRIES";
			return false;
		}
		driver->failed_compute_pso_keys.clear();
		driver->failed_compute_pso_keys_by_library.clear();
	}

	// 3. MDLazyLibrary debug metadata and real Metal compile failure reporting without retry.
	{
		NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
		SHA256Digest broken_key = {};
		broken_key.data[0] = 0x99;
		ShaderCacheEntry *entry = memnew(ShaderCacheEntry(*driver, broken_key));
		entry->name = CharString("TestBrokenMetalShader");
		entry->stage = RDC::SHADER_STAGE_COMPUTE;
		{
			MutexLock lock(driver->_shader_cache_lock);
			driver->_shader_cache.insert(broken_key, entry);
		}
		NS::SharedPtr<MTL::CompileOptions> opts = NS::TransferPtr(MTL::CompileOptions::alloc()->init());
		NS::SharedPtr<NS::String> broken_msl = NS::TransferPtr(NS::String::alloc()->init(
				"kernel void main0( { syntax error intentional", NS::UTF8StringEncoding));
		std::shared_ptr<MDLibrary> lib = MDLibrary::create(entry, driver->device, broken_msl.get(), opts.get(), ShaderLoadStrategy::LAZY);

		if (String::utf8(lib->get_debug_name()) != "TestBrokenMetalShader") {
			r_error = "MDLibrary::get_debug_name() did not return expected shader name";
			return false;
		}
		if (lib->get_debug_stage() != RDC::SHADER_STAGE_COMPUTE) {
			r_error = "MDLibrary::get_debug_stage() did not return SHADER_STAGE_COMPUTE";
			return false;
		}
		NS::SharedPtr<MTL::Library> first = lib->acquire_library();
		if (first) {
			r_error = "Invalid MSL unexpectedly compiled into a valid MTL::Library";
			return false;
		}
		if (lib->get_error() == nullptr || lib->get_error()->localizedDescription() == nullptr) {
			r_error = "Failed MDLazyLibrary did not retain NS::Error diagnostic";
			return false;
		}
		if (lib->get_load_count() != 0u) {
			r_error = "Failed MDLazyLibrary incremented load count";
			return false;
		}
		// Second acquire must stay failed without crashing or incrementing load count.
		NS::SharedPtr<MTL::Library> second = lib->acquire_library();
		if (second || lib->get_load_count() != 0u) {
			r_error = "Second acquire on failed MDLazyLibrary behaved unexpectedly";
			return false;
		}
	}

	return true;
}

bool metal_test_failed_pso_negative_cache_and_library_errors(String &r_error) {
	return RenderingDeviceDriverMetal::test_failed_pso_negative_cache_and_library_errors(r_error);
}
#endif
