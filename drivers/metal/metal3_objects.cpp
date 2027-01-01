/**************************************************************************/
/*  metal3_objects.cpp                                                    */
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

#include "metal3_objects.h"
#include "qa_metal_trim.h"

#include "core/io/native_drain_diagnostic.h"
#include "drivers/metal/metal_utils.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_device_driver_metal3.h"
#include "drivers/metal/rendering_shader_container_metal.h"

#include <algorithm>
#include <memory>

using namespace MTL3;

MDCommandBuffer::MDCommandBuffer(MTL::CommandQueue *p_queue, ::RenderingDeviceDriverMetal *p_device_driver) :
		_scratch(p_device_driver->get_allocator()), queue(p_queue) {
	device_driver = p_device_driver;
	type = MDCommandBufferStateType::None;
	sync_mode = device_driver->sync_mode;
	if (sync_mode != RDM::SyncMode::HazardTracking) {
		_create_level_fences(p_device_driver->get_device());
	}
}

MDCommandBuffer::~MDCommandBuffer() {
	if (tracked_open && device_driver != nullptr) {
		device_driver->open_command_buffers.fetch_sub(1u, std::memory_order_acq_rel);
		tracked_open = false;
	}
	_cancel_pending_wave_completions();
}

void MDCommandBuffer::_cancel_pending_wave_completions() {
	if (pending_wave_completions.is_empty()) {
		return;
	}
	LocalVector<PendingWaveCompletion> dropped = std::move(pending_wave_completions);
	pending_wave_completions.clear();
	for (uint32_t i = 0; i < dropped.size(); ++i) {
		const PendingWaveCompletion &item = dropped[i];
		if (item.callback != nullptr) {
			item.callback(item.userdata, item.exec_seq, false, false);
		}
	}
}

void MDCommandBuffer::_encode_residency(MTL::RenderCommandEncoder *p_enc) {
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		return; // ResourceTracker handles residency + hazards.
	}
	if (device_driver->sync_main_residency_set()) {
		_active_encoder_heaps_generation = device_driver->get_allocator()->get_heap_generation();
		return;
	}
	MetalAllocator *alloc = device_driver->get_allocator();
	if (alloc->get_heap_generation() != _resident_heaps_generation) {
		_resident_heaps.clear();
		_resident_heaps_generation = alloc->get_heaps(_resident_heaps);
	}
	if (!_resident_heaps.is_empty()) {
		p_enc->useHeaps(_resident_heaps.ptr(), _resident_heaps.size(), MTL::RenderStageVertex | MTL::RenderStageFragment);
	}
	_active_encoder_heaps_generation = _resident_heaps_generation;
	device_driver->encode_imported_resources(p_enc);
}

void MDCommandBuffer::_encode_residency(MTL::ComputeCommandEncoder *p_enc) {
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		return;
	}
	if (device_driver->sync_main_residency_set()) {
		_active_encoder_heaps_generation = device_driver->get_allocator()->get_heap_generation();
		return;
	}
	MetalAllocator *alloc = device_driver->get_allocator();
	if (alloc->get_heap_generation() != _resident_heaps_generation) {
		_resident_heaps.clear();
		_resident_heaps_generation = alloc->get_heaps(_resident_heaps);
	}
	if (!_resident_heaps.is_empty()) {
		p_enc->useHeaps(_resident_heaps.ptr(), _resident_heaps.size());
	}
	_active_encoder_heaps_generation = _resident_heaps_generation;
	device_driver->encode_imported_resources(p_enc);
}

// Both render stages on both sides. Narrower masks (update after fragment, wait
// before vertex) would allow more overlap, but the graph does not tell us which
// stage of a pass reads or writes, so use the conservative mask.
static constexpr MTL::RenderStages RENDER_FENCE_STAGES = MTL::RenderStageVertex | MTL::RenderStageFragment;

void MDCommandBuffer::_fence_wait(MTL::RenderCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence, RENDER_FENCE_STAGES);
	}
}

void MDCommandBuffer::_fence_wait(MTL::ComputeCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence);
	}
}

void MDCommandBuffer::_fence_wait(MTL::BlitCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence);
	}
}

void MDCommandBuffer::_fence_update(MTL::RenderCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence, RENDER_FENCE_STAGES);
	}
}

void MDCommandBuffer::_fence_update(MTL::ComputeCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence);
	}
}

void MDCommandBuffer::_fence_update(MTL::BlitCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence);
	}
}

void MDCommandBuffer::begin_label(const char *p_label_name, const Color &p_color) {
	NS::SharedPtr<NS::String> s = NS::TransferPtr(NS::String::alloc()->init(p_label_name, NS::UTF8StringEncoding));
	switch (type) {
		case MDCommandBufferStateType::None:
			command_buffer()->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Render:
			render.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::InlineRender:
			inline_render.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Compute:
			compute.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Blit:
			blit.encoder->pushDebugGroup(s.get());
			break;
	}
	label_stack.push_back({ type, false });
}

void MDCommandBuffer::end_label() {
	if (label_stack.is_empty()) {
		return;
	}
	LabelStackEntry entry = label_stack[label_stack.size() - 1];
	label_stack.remove_at(label_stack.size() - 1);
	if (entry.stale) {
		return;
	}
	switch (entry.type) {
		case MDCommandBufferStateType::None:
			command_buffer()->popDebugGroup();
			break;
		case MDCommandBufferStateType::Render:
			render.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::InlineRender:
			inline_render.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::Compute:
			compute.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::Blit:
			blit.encoder->popDebugGroup();
			break;
	}
}

void MDCommandBuffer::_pop_active_encoder_labels() {
	if (type == MDCommandBufferStateType::None) {
		return;
	}
	for (int64_t i = (int64_t)label_stack.size() - 1; i >= 0; i--) {
		LabelStackEntry &entry = label_stack[i];
		if (entry.stale || entry.type != type) {
			continue;
		}
		switch (type) {
			case MDCommandBufferStateType::Render:
				render.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::InlineRender:
				inline_render.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::Compute:
				compute.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::Blit:
				blit.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::None:
				break;
		}
		entry.stale = true;
	}
}

void MDCommandBuffer::_begin() {
	DEV_ASSERT(!commandBuffer && !state_begin);
	_cancel_pending_wave_completions();
	queue_order_wait_value = 0;
	state_begin = true;
	if (!tracked_open && device_driver != nullptr) {
		device_driver->open_command_buffers.fetch_add(1u, std::memory_order_acq_rel);
		tracked_open = true;
	}
	_fence_wait_current_level = false;
	compute.barrier_since_last_compute_write = false;
	binding_cache.clear();
	_scratch.reset();
	inline_render.reset();
	release_resources();
}

MDCommandBuffer::Alloc MDCommandBuffer::allocate_arg_buffer(uint32_t p_size) {
	return _scratch.allocate(p_size);
}

void MDCommandBuffer::_end() {
	switch (type) {
		case MDCommandBufferStateType::None:
			return;
		case MDCommandBufferStateType::Render:
			return render_end_pass();
		case MDCommandBufferStateType::InlineRender:
			return _end_inline_render();
		case MDCommandBufferStateType::Compute:
			return _end_compute_dispatch();
		case MDCommandBufferStateType::Blit:
			return _end_blit();
	}
}

void MDCommandBuffer::_commit() {
	NativeDrainDiagnostic::Span drain_trace("metal.commit", uintptr_t(this), uintptr_t(device_driver));
	end();
	// An empty recording still needs a native submission for its fence and
	// completion handler. Native command buffers are otherwise created lazily.
	MTL::CommandBuffer *cb = command_buffer();
	CRASH_COND_MSG(cb == nullptr, "Metal command buffer allocation failed before submission.");
	auto *record = device_driver->register_completion_record(cb, 0);
	if (!record) {
		completion_record_failed = true;
		_cancel_pending_wave_completions();
		return;
	}
	if (!pending_wave_completions.is_empty()) {
		auto batch = std::make_shared<LocalVector<PendingWaveCompletion>>(std::move(pending_wave_completions));
		pending_wave_completions.clear();
		cb->addCompletedHandler([batch](MTL::CommandBuffer *p_completed) {
			const bool ok = (p_completed != nullptr &&
					p_completed->status() == MTL::CommandBufferStatusCompleted &&
					p_completed->error() == nullptr);
			for (uint32_t i = 0; i < batch->size(); ++i) {
				const PendingWaveCompletion &item = (*batch)[i];
				if (item.callback != nullptr) {
					item.callback(item.userdata, item.exec_seq, ok, item.gpu_header_written);
				}
			}
		});
	}
	if (!device_driver->active_completion_records) {
		pending_completion_records.push_back(record);
	}
	if (device_driver->active_native_issue_count) {
		++*device_driver->active_native_issue_count;
	}
	{
		NativeDrainDiagnostic::Span submit_trace("metal.cb_commit", uintptr_t(this), uintptr_t(cb), uintptr_t(device_driver));
		cb->commit();
	}
	commandBuffer.reset();
	queue_order_wait_value = 0;
	state_begin = false;
	if (tracked_open && device_driver != nullptr) {
		device_driver->open_command_buffers.fetch_sub(1u, std::memory_order_acq_rel);
		tracked_open = false;
	}
}

MTL::CommandBuffer *MDCommandBuffer::command_buffer() {
	DEV_ASSERT(state_begin);
	if (!commandBuffer) {
		commandBuffer = NS::RetainPtr(queue->commandBuffer());
		if (commandBuffer) {
			queue_order_wait_value = static_cast<MTL3::RenderingDeviceDriverMetal *>(device_driver)->encode_queue_order_wait(commandBuffer.get());
		}
	}
	return commandBuffer.get();
}

void MDCommandBuffer::build_acceleration_structure(MDAccelerationStructure *p_as, MTL::Buffer *p_scratch) {
	_end();
	MTL::AccelerationStructureCommandEncoder *enc = command_buffer()->accelerationStructureCommandEncoder();
	// Participate in the same graph-level barrier chain as blit and compute,
	// including when heap resources use untracked hazards.
	if (MTL::Fence *wait = _fence_to_wait()) {
		enc->waitForFence(wait);
	}
	enc->buildAccelerationStructure(p_as->resource.get(), p_as->descriptor.get(), p_scratch, 0);
	if (MTL::Fence *signal = _fence_to_update()) {
		enc->updateFence(signal);
	}
	enc->endEncoding();
}

void MDCommandBuffer::pipeline_barrier(BitField<RDD::PipelineStageBits> p_src_stages,
		BitField<RDD::PipelineStageBits> p_dst_stages,
		VectorView<RDD::MemoryAccessBarrier> p_memory_barriers,
		VectorView<RDD::BufferBarrier> p_buffer_barriers,
		VectorView<RDD::TextureBarrier> p_texture_barriers,
		VectorView<RDD::AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	if (type == MDCommandBufferStateType::Compute && compute.encoder) {
		constexpr uint64_t kComputeOnlyStages =
				uint64_t(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT) |
				uint64_t(RDD::PIPELINE_STAGE_TOP_OF_PIPE_BIT) |
				uint64_t(RDD::PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) |
				uint64_t(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
		const bool compute_only = p_texture_barriers.size() == 0 &&
				p_acceleration_structure_barriers.size() == 0 &&
				((uint64_t(int64_t(p_src_stages)) & ~kComputeOnlyStages) == 0) &&
				((uint64_t(int64_t(p_dst_stages)) & ~kComputeOnlyStages) == 0);
		if (compute_only) {
			if (compute.wrote_texture_since_barrier) {
				compute_memory_barrier();
			} else {
				_compute_emit_buffer_barrier_if_needed(compute.encoder.get());
			}
			return;
		}
		_end_compute_dispatch();
		_fence_wait_current_level = true;
		return;
	}
	// Nothing to do. Ordering between levels is carried by the level fences,
	// which are driven by command_group_begin/command_group_end. The only live
	// caller for Metal is the render graph's _group_barriers_for_render_commands;
	// the transfer-worker calls in rendering_device.cpp are gated on
	// API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS, which Metal returns false
	// for, and RenderingDevice exposes no public barrier API.
	DEV_ASSERT(!(render.encoder || compute.encoder || blit.encoder || inline_render.encoder));
}

#pragma mark - Timestamp

// metal-cpp does not expose MTLCounterDontSample or MTLCounterErrorValue.
static constexpr NS::UInteger COUNTER_DONT_SAMPLE = NS::UIntegerMax;
static constexpr uint64_t COUNTER_ERROR_VALUE = UINT64_MAX;

QueryPool *QueryPool::create(MTL::Device *p_device, uint32_t p_count) {
	MTL::CounterSet *counter_set = nullptr;
	NS::Array *counter_sets = p_device->counterSets();
	for (NS::UInteger i = 0; i < counter_sets->count(); i++) {
		MTL::CounterSet *cs = counter_sets->object<MTL::CounterSet>(i);
		if (cs->name()->isEqualToString(MTL::CommonCounterSetTimestamp)) {
			counter_set = cs;
			break;
		}
	}
	if (counter_set == nullptr) {
		return nullptr;
	}

	NS::SharedPtr<MTL::CounterSampleBufferDescriptor> desc = NS::TransferPtr(MTL::CounterSampleBufferDescriptor::alloc()->init());
	desc->setCounterSet(counter_set);
	// Shared storage makes the samples resolvable on the CPU, so no blit pass is
	// needed to convert them.
	desc->setStorageMode(MTL::StorageModeShared);
	desc->setSampleCount(p_count);

	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::CounterSampleBuffer> sample_buffer = NS::TransferPtr(p_device->newCounterSampleBuffer(desc.get(), &error));
	ERR_FAIL_COND_V_MSG(error != nullptr, nullptr, vformat("Failed to create counter sample buffer: %s", String(error->localizedDescription()->utf8String())));

	QueryPool *pool = memnew(QueryPool);
	pool->sample_buffer = sample_buffer;
	pool->dummy_buffer = NS::TransferPtr(p_device->newBuffer(1, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked));
	pool->count = p_count;
	return pool;
}

void QueryPool::get_results(uint32_t p_count, uint64_t *r_results) {
	NS::Data *data = sample_buffer->resolveCounterRange(NS::Range::Make(0, p_count));
	ERR_FAIL_NULL(data);
	const MTL::CounterResultTimestamp *src = (const MTL::CounterResultTimestamp *)data->bytes();
	uint64_t last = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		// A slot the GPU never wrote resolves to the error value; hold the previous
		// reading so the profiler reports a zero length span rather than garbage.
		last = src[i].timestamp == COUNTER_ERROR_VALUE ? last : src[i].timestamp;
		r_results[i] = last;
	}
}

void MDCommandBuffer::timestamp_write(QueryPool *p_pool, uint32_t p_index, MTL::Fence *p_fence) {
	if (type == MDCommandBufferStateType::Render) {
		if (render.encoder) {
			render.encoder->sampleCountersInBuffer(p_pool->get_sample_buffer(), p_index, true);
		}
		return;
	}
	end();

	NS::SharedPtr<MTL::BlitPassDescriptor> desc = NS::TransferPtr(MTL::BlitPassDescriptor::alloc()->init());
	MTL::BlitPassSampleBufferAttachmentDescriptor *sba = desc->sampleBufferAttachments()->object(0);
	sba->setSampleBuffer(p_pool->get_sample_buffer());
	sba->setStartOfEncoderSampleIndex(p_index);
	sba->setEndOfEncoderSampleIndex(COUNTER_DONT_SAMPLE);

	// A self contained encoder: the state machine stays in the None state, so this
	// must not go through _ensure_blit_encoder(), which cannot take a descriptor.
	MTL::BlitCommandEncoder *enc = command_buffer()->blitCommandEncoder(desc.get());
#ifdef DEV_ENABLED
	enc->setLabel(NS::String::string(vformat("Timestamp %03d", p_index).utf8().get_data(), NS::UTF8StringEncoding));
#endif
	_fence_wait(enc);
	enc->waitForFence(p_fence);
	// An encoder with no commands may be elided, which would drop the sample.
	enc->fillBuffer(p_pool->get_dummy_buffer(), NS::Range::Make(0, 1), 0);
	_fence_update(enc);
	enc->updateFence(p_fence);
	enc->endEncoding();
}

void MDCommandBuffer::bind_pipeline(RDD::PipelineID p_pipeline) {
	MDPipeline *p = (MDPipeline *)(p_pipeline.id);

	// End the current encoder if the new pipeline requires a new encoder type.
	if (type == MDCommandBufferStateType::InlineRender) {
		_end_inline_render();
	} else if (type == MDCommandBufferStateType::Blit) {
		_end_blit();
	}

	if (p->type == MDPipelineType::Render) {
		DEV_ASSERT(type == MDCommandBufferStateType::Render);
		MDRenderPipeline *rp = (MDRenderPipeline *)p;

		if (!render.encoder) {
			// This error would happen if the render pass failed.
			ERR_FAIL_NULL_MSG(render.desc.get(), "Render pass descriptor is null.");

			// This condition occurs when there are no attachments when calling render_next_subpass()
			// and is due to the SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS flag.
			render.desc->setDefaultRasterSampleCount(static_cast<NS::UInteger>(rp->sample_count));

			render.encoder = NS::RetainPtr(command_buffer()->renderCommandEncoder(render.desc.get()));
			render.clear_arg_buffer_cache();
			render.encoder_raster = MDRenderPipeline::RasterState();
			render.invalidate_encoder_bindings();
			_encode_residency(render.encoder.get());
			_fence_wait(render.encoder.get());
		}

		if (render.pipeline != rp) {
			if (render.pipeline && render.pipeline->shader != rp->shader) {
				// Push constants belong to the previous shader; RD requires them to be supplied again.
				render.dirty.clear_flag(RenderState::DIRTY_PUSH);
				push_constant_binding = MetalPushConstantBinding();
				if (render.pipeline->shader->uses_argument_buffers != rp->shader->uses_argument_buffers) {
					// Baked and runtime-compiled shaders can differ in binding model (direct slot vs argument buffers).
					// Both write the same encoder buffer slots, but each tracks them in its own cache.
					binding_cache.buffers.clear();
					render.clear_arg_buffer_cache();
				}
			}
			render.dirty.set_flag((RenderState::DirtyFlag)(RenderState::DIRTY_PIPELINE | RenderState::DIRTY_RASTER));
			// Mark all uniforms as dirty, as variants of a shader pipeline may have a different entry point ABI,
			// due to setting force_active_argument_buffer_resources = true for spirv_cross::CompilerMSL::Options.
			//
			// binding_cache is kept, so unchanged bindings are not reissued. Slots written outside the
			// cache (push constants, view mask) are invalidated at the write site in _render_set_dirty_state.
			render.mark_uniforms_dirty();
			render.pipeline = rp;
			render.raster_state = rp->raster_state;
		}
	} else if (p->type == MDPipelineType::Compute) {
		DEV_ASSERT(type == MDCommandBufferStateType::Compute);

		MDComputePipeline *cp = (MDComputePipeline *)p;
		if (compute.pipeline != cp) {
			const bool both_arg_buffers = compute.pipeline != nullptr &&
					compute.pipeline->shader->uses_argument_buffers &&
					cp->shader->uses_argument_buffers;
			if (!compute.pipeline || compute.pipeline->shader != cp->shader) {
				// Push constants belong to the previous shader; RD requires them to be supplied again.
				compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
				push_constant_binding = MetalPushConstantBinding();
			}
			compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
			if (!both_arg_buffers) {
				binding_cache.clear();
			}
			compute.mark_uniforms_dirty();
			compute.pipeline = cp;
			compute.current_pipeline_writes_texture = (cp->shader != nullptr && cp->shader->writes_texture);
		}
	}
}

void MDCommandBuffer::mark_push_constants_dirty() {
	switch (type) {
		case MDCommandBufferStateType::Render:
			render.dirty.set_flag(RenderState::DirtyFlag::DIRTY_PUSH);
			break;
		case MDCommandBufferStateType::Compute:
			compute.dirty.set_flag(ComputeState::DirtyFlag::DIRTY_PUSH);
			break;
		default:
			break;
	}
}

MTL::BlitCommandEncoder *MDCommandBuffer::_ensure_blit_encoder() {
	switch (type) {
		case MDCommandBufferStateType::None:
			break;
		case MDCommandBufferStateType::Render:
			render_end_pass();
			break;
		case MDCommandBufferStateType::InlineRender:
			_end_inline_render();
			break;
		case MDCommandBufferStateType::Compute:
			_end_compute_dispatch();
			break;
		case MDCommandBufferStateType::Blit:
			return blit.encoder.get();
	}

	type = MDCommandBufferStateType::Blit;
	blit.encoder = NS::RetainPtr(command_buffer()->blitCommandEncoder());
	_fence_wait(blit.encoder.get());

	return blit.encoder.get();
}

void MDCommandBuffer::resolve_texture(RDD::TextureID p_src_texture, RDD::TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, RDD::TextureID p_dst_texture, RDD::TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_src_texture)->texture.get();
	MTL::Texture *dst_tex = rid::get<RDM::TextureInfo>(p_dst_texture)->texture.get();

	NS::SharedPtr<MTL::RenderPassDescriptor> mtlRPD = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());
	MTL::RenderPassColorAttachmentDescriptor *mtlColorAttDesc = mtlRPD->colorAttachments()->object(0);
	mtlColorAttDesc->setLoadAction(MTL::LoadActionLoad);
	mtlColorAttDesc->setStoreAction(MTL::StoreActionMultisampleResolve);

	mtlColorAttDesc->setTexture(src_tex);
	mtlColorAttDesc->setResolveTexture(dst_tex);
	mtlColorAttDesc->setLevel(p_src_mipmap);
	mtlColorAttDesc->setSlice(p_src_layer);
	mtlColorAttDesc->setResolveLevel(p_dst_mipmap);
	mtlColorAttDesc->setResolveSlice(p_dst_layer);
	MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(mtlRPD.get());
	enc->setLabel(MTLSTR("Resolve Image"));
	_set_inline_render_encoder(enc);
}

void MDCommandBuffer::clear_color_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, const Color &p_color, const RDD::TextureSubresourceRange &p_subresources) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	if (src_tex->parentTexture()) {
		// Clear via the parent texture rather than the view.
		src_tex = src_tex->parentTexture();
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	if (pf.isDepthFormat(src_tex->pixelFormat()) || pf.isStencilFormat(src_tex->pixelFormat())) {
		ERR_FAIL_MSG("invalid: depth or stencil texture format");
	}

	NS::SharedPtr<MTL::RenderPassDescriptor> desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());

	if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
		MTL::RenderPassColorAttachmentDescriptor *caDesc = desc->colorAttachments()->object(0);
		caDesc->setTexture(src_tex);
		caDesc->setLoadAction(MTL::LoadActionClear);
		caDesc->setStoreAction(MTL::StoreActionStore);
		caDesc->setClearColor(MTL::ClearColor(p_color.r, p_color.g, p_color.b, p_color.a));

		// Extract the mipmap levels that are to be updated.
		uint32_t mipLvlStart = p_subresources.base_mipmap;
		uint32_t mipLvlCnt = p_subresources.mipmap_count;
		uint32_t mipLvlEnd = mipLvlStart + mipLvlCnt;

		NS::UInteger levelCount = src_tex->mipmapLevelCount();

		// Extract the cube or array layers (slices) that are to be updated.
		bool is3D = src_tex->textureType() == MTL::TextureType3D;
		uint32_t layerStart = is3D ? 0 : p_subresources.base_layer;
		uint32_t layerCnt = p_subresources.layer_count;
		uint32_t layerEnd = layerStart + layerCnt;

		const MetalFeatures &features = device_driver->get_device_properties().features;

		// Iterate across mipmap levels and layers, and perform an empty render to clear each.
		for (uint32_t mipLvl = mipLvlStart; mipLvl < mipLvlEnd; mipLvl++) {
			ERR_FAIL_INDEX_MSG(mipLvl, levelCount, "mip level out of range");

			caDesc->setLevel(mipLvl);

			// If a 3D image, we need to get the depth for each level.
			if (is3D) {
				layerCnt = mipmapLevelSizeFromTexture(src_tex, mipLvl).depth;
				layerEnd = layerStart + layerCnt;
			}

			if ((features.layeredRendering && src_tex->sampleCount() == 1) || features.multisampleLayeredRendering) {
				// We can clear all layers at once.
				if (is3D) {
					caDesc->setDepthPlane(layerStart);
				} else {
					caDesc->setSlice(layerStart);
				}
				desc->setRenderTargetArrayLength(layerCnt);
				MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
				enc->setLabel(MTLSTR("Clear Image"));
				if (mipLvl + 1 == mipLvlEnd) {
					_set_inline_render_encoder(enc);
				} else {
					_fence_update(enc);
					enc->endEncoding();
				}
			} else {
				for (uint32_t layer = layerStart; layer < layerEnd; layer++) {
					if (is3D) {
						caDesc->setDepthPlane(layer);
					} else {
						caDesc->setSlice(layer);
					}
					MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
					enc->setLabel(MTLSTR("Clear Image"));
					if (mipLvl + 1 == mipLvlEnd && layer + 1 == layerEnd) {
						_set_inline_render_encoder(enc);
					} else {
						_fence_update(enc);
						enc->endEncoding();
					}
				}
			}
		}
	}
}

void MDCommandBuffer::clear_buffer(RDD::BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	if (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr &&
			device_driver->supports_compute_batch_transfers() &&
			p_buffer.id != 0 && p_size > 0u && ((p_offset | p_size) & 3ull) == 0ull) {
		RDD::BufferBatchClear bc;
		bc.buffer = p_buffer;
		bc.offset = p_offset;
		bc.size = p_size;
		clear_buffer_batch(VectorView(&bc, 1u));
		return;
	}
	MTL::BlitCommandEncoder *blit_enc = _ensure_blit_encoder();
	const RDM::BufferInfo *buffer = (const RDM::BufferInfo *)p_buffer.id;

	blit_enc->fillBuffer(buffer->buffer.get(), NS::Range(p_offset, p_size), 0);
}

void MDCommandBuffer::clear_buffer_batch(VectorView<RDD::BufferBatchClear> p_clears) {
	const uint32_t count = p_clears.size();
	if (count == 0u) {
		return;
	}
	ERR_FAIL_COND(!p_clears.ptr());
	const bool restore_compute = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);

	// Fast path on Metal 3 Barriers mode (Apple Silicon with GPU addresses & heap residency):
	// Collapse hundreds/thousands of serial blit fillBuffer() calls into 1-2 coalesced uint4
	// compute dispatches (small <= 1 KiB, bulk > 1 KiB) inside the active compute encoder.
	if (device_driver->supports_compute_batch_transfers()) {
		MTL::ComputePipelineState *small_pso = device_driver->get_scatter_clear_small_pipeline();
		MTL::ComputePipelineState *bulk_pso = device_driver->get_scatter_clear_bulk_pipeline();
		if (likely(small_pso != nullptr)) {
			const bool can_use_bulk = (bulk_pso != nullptr && bulk_pso->maxTotalThreadsPerThreadgroup() >= 64u);

			struct ScatterClearDesc {
				uint64_t dst_addr;
				uint32_t size_bytes;
				uint32_t align16;
			};
			static_assert(sizeof(ScatterClearDesc) == 16, "ScatterClearDesc must match MSL struct size");

			static constexpr uint64_t SMALL_CLEAR_MAX_BYTES = 1024ull;
			static constexpr uint64_t SMALL_CLEAR_CHUNK_BYTES = 256ull;
			static constexpr uint64_t BULK_CLEAR_CHUNK_BYTES = 4096ull;
			static constexpr uint32_t MAX_SMALL_CLEAR_DESCS = 16384u; // 256 KiB scratch
			static constexpr uint32_t MAX_BULK_CLEAR_DESCS = 16384u; // 256 KiB scratch, up to 64 MiB bulk clear per batch
			static_assert(MAX_SMALL_CLEAR_DESCS * sizeof(ScatterClearDesc) <= MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE,
					"Small clear descriptor table must fit in a single MDRingBuffer segment");
			static_assert(MAX_BULK_CLEAR_DESCS * sizeof(ScatterClearDesc) <= MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE,
					"Bulk clear descriptor table must fit in a single MDRingBuffer segment");

			thread_local LocalVector<ScatterClearDesc> tls_small_descs;
			thread_local LocalVector<ScatterClearDesc> tls_bulk_descs;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_writes;
			thread_local LocalVector<RDD::BufferBatchClear> tls_fallback;

			tls_small_descs.clear();
			tls_bulk_descs.clear();
			tls_non_heap_writes.clear();
			tls_fallback.clear();

			MTL::Buffer *last_non_heap_write = nullptr;
			auto record_non_heap_write = [&](MTL::Buffer *p_buf) {
				if (unlikely(p_buf != last_non_heap_write)) {
					bool seen = false;
					for (uint32_t ni = 0; ni < tls_non_heap_writes.size(); ++ni) {
						if (tls_non_heap_writes[ni] == p_buf) {
							seen = true;
							break;
						}
					}
					if (!seen) {
						tls_non_heap_writes.push_back(p_buf);
					}
					last_non_heap_write = p_buf;
				}
			};

			for (uint32_t i = 0; i < count; ++i) {
#if defined(__GNUC__) || defined(__clang__)
				if (i + 4u < count) {
					const RDD::BufferBatchClear &pf = p_clears[i + 4u];
					if (likely(pf.buffer.id)) {
						__builtin_prefetch((const void *)pf.buffer.id, 0, 1);
					}
				}
#endif
				const RDD::BufferBatchClear &c = p_clears[i];
				if (unlikely(!c.buffer.id || c.size == 0u)) {
					continue;
				}
				const RDM::BufferInfo *buf_info = (const RDM::BufferInfo *)c.buffer.id;
				MTL::Buffer *dst_mtl = buf_info->buffer.get();
				if (unlikely(!dst_mtl)) {
					continue;
				}
				const uint64_t base_addr = buf_info->gpu_address;
				if (unlikely(base_addr == 0ull || ((base_addr | c.offset | c.size) & 3ull) != 0ull)) {
					tls_fallback.push_back(c);
					continue;
				}
				const uint64_t dst_addr = base_addr + c.offset;
				if (c.size <= SMALL_CLEAR_MAX_BYTES || !can_use_bulk) {
					const uint64_t chunks64 = (c.size - 1ull) / SMALL_CLEAR_CHUNK_BYTES + 1ull;
					if (unlikely(chunks64 > MAX_SMALL_CLEAR_DESCS || tls_small_descs.size() + uint32_t(chunks64) > MAX_SMALL_CLEAR_DESCS)) {
						tls_fallback.push_back(c);
						continue;
					}
					if (unlikely(!buf_info->allocation.is_valid())) {
						record_non_heap_write(dst_mtl);
					}
					uint64_t rem = c.size;
					uint64_t cur = dst_addr;
					while (rem > 0ull) {
						const uint64_t step = MIN(rem, SMALL_CLEAR_CHUNK_BYTES);
						const uint32_t align16 = ((cur & 15ull) == 0ull) ? 1u : 0u;
						tls_small_descs.push_back({ cur, uint32_t(step), align16 });
						cur += step;
						rem -= step;
					}
				} else {
					const uint64_t chunks64 = (c.size - 1ull) / BULK_CLEAR_CHUNK_BYTES + 1ull;
					if (unlikely(chunks64 > MAX_BULK_CLEAR_DESCS || tls_bulk_descs.size() + uint32_t(chunks64) > MAX_BULK_CLEAR_DESCS)) {
						tls_fallback.push_back(c);
						continue;
					}
					if (unlikely(!buf_info->allocation.is_valid())) {
						record_non_heap_write(dst_mtl);
					}
					uint64_t rem = c.size;
					uint64_t cur = dst_addr;
					while (rem > 0ull) {
						const uint64_t step = MIN(rem, BULK_CLEAR_CHUNK_BYTES);
						const uint32_t align16 = ((cur & 15ull) == 0ull) ? 1u : 0u;
						tls_bulk_descs.push_back({ cur, uint32_t(step), align16 });
						cur += step;
						rem -= step;
					}
				}
			}

			const uint32_t small_count = tls_small_descs.size();
			const uint32_t bulk_count = tls_bulk_descs.size();
			if (small_count == 0u && bulk_count == 0u && tls_fallback.is_empty()) {
				return;
			}

			// Allocate scratch descriptor tables before opening/updating compute residency
			// so any newly created heap from _scratch.allocate() is made resident before dispatch.
			MDRingBuffer::Allocation small_alloc;
			MDRingBuffer::Allocation bulk_alloc;
			bool scratch_ok = true;
			if (small_count > 0u) {
				const uint32_t small_bytes = small_count * uint32_t(sizeof(ScatterClearDesc));
				small_alloc = _scratch.allocate(small_bytes);
				if (likely(small_alloc.is_valid())) {
					memcpy(small_alloc.ptr, tls_small_descs.ptr(), small_bytes);
				} else {
					scratch_ok = false;
				}
			}
			if (scratch_ok && bulk_count > 0u) {
				const uint32_t bulk_bytes = bulk_count * uint32_t(sizeof(ScatterClearDesc));
				bulk_alloc = _scratch.allocate(bulk_bytes);
				if (likely(bulk_alloc.is_valid())) {
					memcpy(bulk_alloc.ptr, tls_bulk_descs.ptr(), bulk_bytes);
				} else {
					scratch_ok = false;
				}
			}

			if (likely(scratch_ok)) {
				bool dispatched_compute = false;
				if (small_count > 0u || bulk_count > 0u) {
					const bool encoder_was_open = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);
					compute_begin_pass();
					MTL::ComputeCommandEncoder *enc = compute.encoder.get();
					if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
						_encode_residency(enc);
					}
					if (unlikely(!tls_non_heap_writes.is_empty())) {
						enc->useResources((const MTL::Resource *const *)tls_non_heap_writes.ptr(), tls_non_heap_writes.size(), MTL::ResourceUsageWrite);
					}
					if (encoder_was_open) {
						_compute_emit_buffer_barrier_if_needed(enc);
					}

					if (small_count > 0u) {
						const uint32_t tg = MIN(64u, uint32_t(small_pso->maxTotalThreadsPerThreadgroup()));
						enc->setComputePipelineState(small_pso);
						enc->setBuffer(small_alloc.buffer, small_alloc.offset, 0);
						enc->setBytes(&small_count, sizeof(uint32_t), 1);
						enc->dispatchThreadgroups(MTL::Size((small_count + tg - 1u) / tg, 1, 1), MTL::Size(tg, 1, 1));
						compute.barrier_since_last_compute_write = false;
					}
					if (bulk_count > 0u) {
						// No barrier between scatter_clear_small and scatter_clear_bulk: disjoint targets (and all writes are 0).
						enc->setComputePipelineState(bulk_pso);
						enc->setBuffer(bulk_alloc.buffer, bulk_alloc.offset, 0);
						enc->setBytes(&bulk_count, sizeof(uint32_t), 1);
						enc->dispatchThreadgroups(MTL::Size(bulk_count, 1, 1), MTL::Size(64, 1, 1));
						compute.barrier_since_last_compute_write = false;
					}

					// Ensure all zero-clears are visible to any subsequent copy_buffer_batch or
					// compute_list reusing this concurrent MTLComputeCommandEncoder.
					enc->memoryBarrier(MTL::BarrierScopeBuffers);
					compute.barrier_since_last_compute_write = true;

					compute.pipeline = nullptr;
					compute.current_pipeline_writes_texture = false;
					compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
					compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
					push_constant_binding = MetalPushConstantBinding();
					push_constant_data_len = 0;
					compute.mark_uniforms_dirty();
					memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
					memset(compute.bound_arg_offsets, 0, sizeof(compute.bound_arg_offsets));
					compute.last_push_binding = UINT32_MAX;
					binding_cache.clear();
					dispatched_compute = true;
				}

				if (unlikely(!tls_fallback.is_empty())) {
					MTL::BlitCommandEncoder *blit_enc = nullptr;
					for (uint32_t i = 0; i < tls_fallback.size(); ++i) {
						const RDD::BufferBatchClear &c = tls_fallback[i];
						const RDM::BufferInfo *buf_info = (const RDM::BufferInfo *)c.buffer.id;
						if (likely(buf_info && buf_info->buffer.get() && c.size > 0u)) {
							if (unlikely(blit_enc == nullptr)) {
								if (dispatched_compute || restore_compute) {
									_end_compute_dispatch();
									_fence_wait_current_level = true;
								}
								blit_enc = _ensure_blit_encoder();
							}
							blit_enc->fillBuffer(buf_info->buffer.get(), NS::Range(c.offset, c.size), 0);
						}
					}
					if (restore_compute && blit_enc != nullptr) {
						_end_blit();
						_fence_wait_current_level = true;
						compute_begin_pass();
					}
				}
				return;
			}
		}
	}

	// Batched blit fallback: acquire blit encoder once for all valid clears.
	MTL::BlitCommandEncoder *blit_enc = nullptr;
	for (uint32_t i = 0; i < count; ++i) {
		const RDD::BufferBatchClear &c = p_clears[i];
		if (unlikely(!c.buffer.id || c.size == 0u)) {
			continue;
		}
		const RDM::BufferInfo *buf_info = (const RDM::BufferInfo *)c.buffer.id;
		if (unlikely(!buf_info->buffer.get())) {
			continue;
		}
		if (unlikely(blit_enc == nullptr)) {
			if (restore_compute) {
				_end_compute_dispatch();
				_fence_wait_current_level = true;
			}
			blit_enc = _ensure_blit_encoder();
		}
		blit_enc->fillBuffer(buf_info->buffer.get(), NS::Range(c.offset, c.size), 0);
	}
	if (restore_compute && blit_enc != nullptr) {
		_end_blit();
		_fence_wait_current_level = true;
		compute_begin_pass();
	}
}

void MDCommandBuffer::clear_depth_stencil_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const RDD::TextureSubresourceRange &p_subresources) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	if (src_tex->parentTexture()) {
		// Clear via the parent texture rather than the view.
		src_tex = src_tex->parentTexture();
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	bool is_depth_format = pf.isDepthFormat(src_tex->pixelFormat());
	bool is_stencil_format = pf.isStencilFormat(src_tex->pixelFormat());

	if (!is_depth_format && !is_stencil_format) {
		ERR_FAIL_MSG("invalid: color texture format");
	}

	bool clear_depth = is_depth_format && p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT);
	bool clear_stencil = is_stencil_format && p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT);

	if (clear_depth || clear_stencil) {
		NS::SharedPtr<MTL::RenderPassDescriptor> desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());

		MTL::RenderPassDepthAttachmentDescriptor *daDesc = desc->depthAttachment();
		if (clear_depth) {
			daDesc->setTexture(src_tex);
			daDesc->setLoadAction(MTL::LoadActionClear);
			daDesc->setStoreAction(MTL::StoreActionStore);
			daDesc->setClearDepth(p_depth);
		}

		MTL::RenderPassStencilAttachmentDescriptor *saDesc = desc->stencilAttachment();
		if (clear_stencil) {
			saDesc->setTexture(src_tex);
			saDesc->setLoadAction(MTL::LoadActionClear);
			saDesc->setStoreAction(MTL::StoreActionStore);
			saDesc->setClearStencil(p_stencil);
		}

		// Extract the mipmap levels that are to be updated.
		uint32_t mipLvlStart = p_subresources.base_mipmap;
		uint32_t mipLvlCnt = p_subresources.mipmap_count;
		uint32_t mipLvlEnd = mipLvlStart + mipLvlCnt;

		uint32_t levelCount = src_tex->mipmapLevelCount();

		// Extract the cube or array layers (slices) that are to be updated.
		bool is3D = src_tex->textureType() == MTL::TextureType3D;
		uint32_t layerStart = is3D ? 0 : p_subresources.base_layer;
		uint32_t layerCnt = p_subresources.layer_count;
		uint32_t layerEnd = layerStart + layerCnt;

		const MetalFeatures &features = device_driver->get_device_properties().features;

		// Iterate across mipmap levels and layers, and perform and empty render to clear each.
		for (uint32_t mipLvl = mipLvlStart; mipLvl < mipLvlEnd; mipLvl++) {
			ERR_FAIL_INDEX_MSG(mipLvl, levelCount, "mip level out of range");

			if (clear_depth) {
				daDesc->setLevel(mipLvl);
			}
			if (clear_stencil) {
				saDesc->setLevel(mipLvl);
			}

			// If a 3D image, we need to get the depth for each level.
			if (is3D) {
				layerCnt = mipmapLevelSizeFromTexture(src_tex, mipLvl).depth;
				layerEnd = layerStart + layerCnt;
			}

			if ((features.layeredRendering && src_tex->sampleCount() == 1) || features.multisampleLayeredRendering) {
				// We can clear all layers at once.
				if (is3D) {
					if (clear_depth) {
						daDesc->setDepthPlane(layerStart);
					}
					if (clear_stencil) {
						saDesc->setDepthPlane(layerStart);
					}
				} else {
					if (clear_depth) {
						daDesc->setSlice(layerStart);
					}
					if (clear_stencil) {
						saDesc->setSlice(layerStart);
					}
				}
				desc->setRenderTargetArrayLength(layerCnt);
				MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
				enc->setLabel(MTLSTR("Clear Image"));
				if (mipLvl + 1 == mipLvlEnd) {
					_set_inline_render_encoder(enc);
				} else {
					_fence_update(enc);
					enc->endEncoding();
				}
			} else {
				for (uint32_t layer = layerStart; layer < layerEnd; layer++) {
					if (is3D) {
						if (clear_depth) {
							daDesc->setDepthPlane(layer);
						}
						if (clear_stencil) {
							saDesc->setDepthPlane(layer);
						}
					} else {
						if (clear_depth) {
							daDesc->setSlice(layer);
						}
						if (clear_stencil) {
							saDesc->setSlice(layer);
						}
					}
					MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
					enc->setLabel(MTLSTR("Clear Image"));
					if (mipLvl + 1 == mipLvlEnd && layer + 1 == layerEnd) {
						_set_inline_render_encoder(enc);
					} else {
						_fence_update(enc);
						enc->endEncoding();
					}
				}
			}
		}
	}
}

void MDCommandBuffer::copy_buffer(RDD::BufferID p_src_buffer, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferCopyRegion> p_regions) {
	const uint32_t region_count = p_regions.size();
	if (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr &&
			sync_mode == RDM::SyncMode::Barriers &&
			device_driver->get_device_properties().features.supports_gpu_address &&
			p_src_buffer.id != 0 && p_dst_buffer.id != 0 &&
			region_count > 0u && region_count <= 64u) {
		bool all_small = true;
		for (uint32_t i = 0; i < region_count; i++) {
			if (p_regions[i].size > 4096ull) {
				all_small = false;
				break;
			}
		}
		if (all_small) {
			RDD::BufferBatchCopy stack_copies[64];
			for (uint32_t i = 0; i < region_count; i++) {
				stack_copies[i].source = p_src_buffer;
				stack_copies[i].destination = p_dst_buffer;
				stack_copies[i].region = p_regions[i];
			}
			copy_buffer_batch(VectorView(stack_copies, region_count));
			return;
		}
	}

	const RDM::BufferInfo *src = (const RDM::BufferInfo *)p_src_buffer.id;
	const RDM::BufferInfo *dst = (const RDM::BufferInfo *)p_dst_buffer.id;

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();
	MTL::Buffer *src_buf = src->buffer.get();
	MTL::Buffer *dst_buf = dst->buffer.get();

	for (uint32_t i = 0; i < region_count; i++) {
		const RDD::BufferCopyRegion &region = p_regions[i];
		enc->copyFromBuffer(src_buf, region.src_offset,
				dst_buf, region.dst_offset, region.size);
	}
}

void MDCommandBuffer::copy_buffer_batch(VectorView<RDD::BufferBatchCopy> p_copies) {
	const uint32_t count = p_copies.size();
	if (count == 0u) {
		return;
	}

	// Fast path on Metal 3 Barriers mode (Apple Silicon with GPU addresses & heap residency):
	// Collapse hundreds/thousands of small blit copyFromBuffer() calls into 1 GPU compute
	// scatter/gather dispatch while preserving exact sequential RAW/WAW/WAR semantics.
	// Also stay in compute when a compute encoder is already open (e.g. right after clear_buffer_batch)
	// to avoid an unnecessary Compute -> Blit -> Compute encoder switch.
	const bool encoder_already_compute = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);
	if (sync_mode == RDM::SyncMode::Barriers &&
			(count >= 16u || encoder_already_compute) &&
			device_driver->get_device_properties().features.supports_gpu_address) {
		MTL::ComputePipelineState *pso = device_driver->get_scatter_copy_pipeline();
		if (likely(pso != nullptr)) {
			struct ScatterCopyDesc {
				uint64_t src_addr;
				uint64_t dst_addr;
				uint32_t size_bytes;
				uint32_t align_mode;
			};
			static_assert(sizeof(ScatterCopyDesc) == 24, "ScatterCopyDesc must match MSL struct size");

			struct WaveRange {
				uint32_t start;
				uint32_t count;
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
			static constexpr uint32_t TRACK_TABLE_SIZE = 1024u;
			static constexpr uint32_t TRACK_TABLE_MASK = TRACK_TABLE_SIZE - 1u;
			static constexpr uint32_t MAX_CHUNK_BYTES = 256u;
			static constexpr uint64_t MAX_SINGLE_COPY_BYTES = 4096ull;
			static constexpr uint32_t MAX_TOTAL_DESCS = 16384u;

			thread_local LocalVector<ScatterCopyDesc> tls_descs;
			thread_local LocalVector<WaveRange> tls_waves;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_reads;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_writes;
			thread_local LocalVector<WriteTrackEntry> tls_write_track;
			thread_local LocalVector<ReadTrackEntry> tls_read_track;
			thread_local uint32_t tls_track_epoch = 0u;

			if (unlikely(tls_write_track.size() != TRACK_TABLE_SIZE)) {
				tls_write_track.resize(TRACK_TABLE_SIZE);
				tls_read_track.resize(TRACK_TABLE_SIZE);
			}

			tls_descs.clear();
			tls_waves.clear();
			tls_non_heap_reads.clear();
			tls_non_heap_writes.clear();

			auto bump_epoch = [&]() {
				if (++tls_track_epoch == 0u) {
					memset(tls_write_track.ptr(), 0, tls_write_track.size() * sizeof(WriteTrackEntry));
					memset(tls_read_track.ptr(), 0, tls_read_track.size() * sizeof(ReadTrackEntry));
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
				for (uint32_t probe = 0; probe < 16u; ++probe) {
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
				for (uint32_t probe = 0; probe < 16u; ++probe) {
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
				for (uint32_t probe = 0; probe < 16u; ++probe) {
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
				for (uint32_t probe = 0; probe < 16u; ++probe) {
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

			bool can_scatter = true;
			uint32_t wave_start = 0u;
			uint32_t wave_write_entries = 0u;
			uint32_t wave_read_entries = 0u;
			uintptr_t last_src_key = 0u;
			uintptr_t last_dst_key = 0u;
			WriteTrackEntry *last_dst_we = nullptr;
			MTL::Buffer *last_non_heap_read = nullptr;
			MTL::Buffer *last_non_heap_write = nullptr;
			tls_descs.reserve(count);

			for (uint32_t i = 0; i < count; ++i) {
#if defined(__GNUC__) || defined(__clang__)
				if (i + 4u < count) {
					const RDD::BufferBatchCopy &pf = p_copies[i + 4u];
					if (likely(pf.source.id)) {
						__builtin_prefetch((const void *)pf.source.id, 0, 1);
					}
					if (likely(pf.destination.id)) {
						__builtin_prefetch((const void *)pf.destination.id, 0, 1);
					}
				}
#endif
				const RDD::BufferBatchCopy &c = p_copies[i];
				if (unlikely(!c.source.id || !c.destination.id)) {
					ERR_PRINT("Metal: Skipping batched buffer copy with null buffer ID.");
					continue;
				}
				const uint64_t copy_size = c.region.size;
				if (unlikely(copy_size == 0u)) {
					continue;
				}
				const RDM::BufferInfo *src = (const RDM::BufferInfo *)c.source.id;
				const RDM::BufferInfo *dst = (const RDM::BufferInfo *)c.destination.id;
				MTL::Buffer *src_mtl = src->buffer.get();
				MTL::Buffer *dst_mtl = dst->buffer.get();
				const uint64_t src_base = src->gpu_address;
				const uint64_t dst_base = dst->gpu_address;
				if (unlikely(src_mtl == dst_mtl || src_base == 0u || dst_base == 0u || copy_size > MAX_SINGLE_COPY_BYTES)) {
					can_scatter = false;
					break;
				}
				const uint32_t chunks = uint32_t((copy_size + MAX_CHUNK_BYTES - 1u) / MAX_CHUNK_BYTES);
				if (unlikely(tls_descs.size() + chunks > MAX_TOTAL_DESCS)) {
					can_scatter = false;
					break;
				}

				const uintptr_t src_key = uintptr_t(src_mtl);
				const uintptr_t dst_key = uintptr_t(dst_mtl);
				const uint64_t dst_end = c.region.dst_offset + copy_size;
				uint32_t ep = tls_track_epoch;
				bool need_barrier = false;
				bool src_already_in_read = false;
				bool dst_already_updated = false;
				uint32_t src_hash = 0u;
				uint32_t dst_hash = 0u;
				bool have_src_hash = false;
				bool have_dst_hash = false;

				if (unlikely(wave_write_entries >= (TRACK_TABLE_SIZE / 2u) || wave_read_entries >= (TRACK_TABLE_SIZE / 2u))) {
					need_barrier = true;
				} else {
					if (likely(src_key == last_src_key)) {
						src_already_in_read = true;
					} else {
						src_hash = hash_ptr(src_key);
						have_src_hash = true;
						if (unlikely(has_in_write_table(src_key, src_hash, ep) != nullptr)) {
							need_barrier = true;
						}
					}
					if (likely(!need_barrier)) {
						if (likely(dst_key == last_dst_key && last_dst_we != nullptr)) {
							if (unlikely(c.region.dst_offset < last_dst_we->max_end)) {
								need_barrier = true;
							} else {
								last_dst_we->max_end = dst_end;
								dst_already_updated = true;
							}
						} else {
							dst_hash = hash_ptr(dst_key);
							have_dst_hash = true;
							if (unlikely(has_in_read_table(dst_key, dst_hash, ep))) {
								need_barrier = true;
							} else if (WriteTrackEntry *we = has_in_write_table(dst_key, dst_hash, ep)) {
								if (unlikely(c.region.dst_offset < we->max_end)) {
									need_barrier = true;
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

				bool insert_ok = true;
				if (!src_already_in_read) {
					if (!have_src_hash) {
						src_hash = hash_ptr(src_key);
						have_src_hash = true;
					}
					insert_ok = insert_read_table(src_key, src_hash, ep, wave_read_entries);
					if (likely(insert_ok)) {
						last_src_key = src_key;
					}
				}
				if (likely(insert_ok) && !dst_already_updated) {
					if (!have_dst_hash) {
						dst_hash = hash_ptr(dst_key);
						have_dst_hash = true;
					}
					WriteTrackEntry *we = insert_write_table(dst_key, dst_hash, dst_end, ep, wave_write_entries);
					if (likely(we != nullptr)) {
						last_dst_key = dst_key;
						last_dst_we = we;
					} else {
						insert_ok = false;
					}
				}
				if (unlikely(!insert_ok)) {
					if (tls_descs.size() > wave_start) {
						tls_waves.push_back({ wave_start, tls_descs.size() - wave_start });
						wave_start = tls_descs.size();
					}
					wave_write_entries = 0u;
					wave_read_entries = 0u;
					bump_epoch();
					ep = tls_track_epoch;
					if (!have_src_hash) {
						src_hash = hash_ptr(src_key);
					}
					if (!have_dst_hash) {
						dst_hash = hash_ptr(dst_key);
					}
					insert_read_table(src_key, src_hash, ep, wave_read_entries);
					last_src_key = src_key;
					last_dst_we = insert_write_table(dst_key, dst_hash, dst_end, ep, wave_write_entries);
					last_dst_key = last_dst_we ? dst_key : 0u;
				}

				if (unlikely(!src->allocation.is_valid())) {
					if (unlikely(src_mtl != last_non_heap_read)) {
						bool seen = false;
						for (uint32_t ni = 0; ni < tls_non_heap_reads.size(); ++ni) {
							if (tls_non_heap_reads[ni] == src_mtl) {
								seen = true;
								break;
							}
						}
						if (!seen) {
							tls_non_heap_reads.push_back(src_mtl);
						}
						last_non_heap_read = src_mtl;
					}
				}
				if (unlikely(!dst->allocation.is_valid())) {
					if (unlikely(dst_mtl != last_non_heap_write)) {
						bool seen = false;
						for (uint32_t ni = 0; ni < tls_non_heap_writes.size(); ++ni) {
							if (tls_non_heap_writes[ni] == dst_mtl) {
								seen = true;
								break;
							}
						}
						if (!seen) {
							tls_non_heap_writes.push_back(dst_mtl);
						}
						last_non_heap_write = dst_mtl;
					}
				}

				uint64_t s_addr = src_base + c.region.src_offset;
				uint64_t d_addr = dst_base + c.region.dst_offset;
				uint64_t rem = copy_size;
				while (rem > 0u) {
					const uint32_t n = rem > MAX_CHUNK_BYTES ? MAX_CHUNK_BYTES : uint32_t(rem);
					const uint64_t align_bits = s_addr | d_addr | uint64_t(n);
					const uint32_t align_mode = ((align_bits & 15ull) == 0ull) ? 2u : (((align_bits & 3ull) == 0ull) ? 1u : 0u);
					tls_descs.push_back({ s_addr, d_addr, n, align_mode });
					s_addr += n;
					d_addr += n;
					rem -= n;
				}
			}

			if (likely(can_scatter)) {
				const uint32_t total_descs = tls_descs.size();
				if (total_descs == 0u) {
					return;
				}
				if (total_descs > wave_start) {
					tls_waves.push_back({ wave_start, total_descs - wave_start });
				}

				const uint32_t desc_bytes = total_descs * uint32_t(sizeof(ScatterCopyDesc));
				MDRingBuffer::Allocation alloc = _scratch.allocate(desc_bytes);
				if (likely(alloc.is_valid())) {
					memcpy(alloc.ptr, tls_descs.ptr(), desc_bytes);

					// Ensure compute encoder is active and includes any newly allocated scratch heap.
					const bool encoder_was_open = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);
					compute_begin_pass();
					MTL::ComputeCommandEncoder *enc = compute.encoder.get();
					if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
						_encode_residency(enc);
					}
					if (unlikely(!tls_non_heap_reads.is_empty())) {
						enc->useResources((const MTL::Resource *const *)tls_non_heap_reads.ptr(), tls_non_heap_reads.size(), MTL::ResourceUsageRead);
					}
					if (unlikely(!tls_non_heap_writes.is_empty())) {
						enc->useResources((const MTL::Resource *const *)tls_non_heap_writes.ptr(), tls_non_heap_writes.size(), MTL::ResourceUsageWrite);
					}

					if (encoder_was_open) {
						_compute_emit_buffer_barrier_if_needed(enc);
					}
					enc->setComputePipelineState(pso);
					const uint32_t tg = MIN(64u, uint32_t(pso->maxTotalThreadsPerThreadgroup()));
					for (uint32_t w = 0; w < tls_waves.size(); ++w) {
						if (w > 0u) {
							_compute_emit_buffer_barrier_if_needed(enc);
						}
						const WaveRange &wr = tls_waves[w];
						const uint32_t wc = wr.count;
						enc->setBuffer(alloc.buffer, alloc.offset + wr.start * uint32_t(sizeof(ScatterCopyDesc)), 0);
						enc->setBytes(&wc, sizeof(uint32_t), 1);
						enc->dispatchThreadgroups(MTL::Size((wc + tg - 1u) / tg, 1, 1), MTL::Size(tg, 1, 1));
						compute.barrier_since_last_compute_write = false;
					}
					if (!tls_waves.is_empty()) {
						enc->memoryBarrier(MTL::BarrierScopeBuffers);
						compute.barrier_since_last_compute_write = true;
					}

					// Invalidate cached compute state in case compute commands follow in this encoder.
					compute.pipeline = nullptr;
					compute.current_pipeline_writes_texture = false;
					compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
					compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
					push_constant_binding = MetalPushConstantBinding();
					push_constant_data_len = 0;
					compute.mark_uniforms_dirty();
					memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
					memset(compute.bound_arg_offsets, 0, sizeof(compute.bound_arg_offsets));
					compute.last_push_binding = UINT32_MAX;
					binding_cache.clear();
					return;
				}
			}
		}
	}

	// Batched blit fallback: acquire blit encoder once and coalesce adjacent contiguous copies.
	if (encoder_already_compute) {
		_end_compute_dispatch();
		_fence_wait_current_level = true;
	}
	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();
	uint32_t j = 0;
	while (j < count) {
		const RDD::BufferID src_id = p_copies[j].source;
		const RDD::BufferID dst_id = p_copies[j].destination;
		if (unlikely(!src_id.id || !dst_id.id)) {
			ERR_PRINT("Metal: Skipping batched buffer copy with null buffer ID.");
			++j;
			continue;
		}
		MTL::Buffer *src_buf = ((const RDM::BufferInfo *)src_id.id)->buffer.get();
		MTL::Buffer *dst_buf = ((const RDM::BufferInfo *)dst_id.id)->buffer.get();
		RDD::BufferCopyRegion merged = p_copies[j].region;
		++j;
		while (j < count && p_copies[j].source.id == src_id.id && p_copies[j].destination.id == dst_id.id) {
			const RDD::BufferCopyRegion &next = p_copies[j].region;
			if (next.src_offset == merged.src_offset + merged.size &&
					next.dst_offset == merged.dst_offset + merged.size) {
				merged.size += next.size;
			} else {
				enc->copyFromBuffer(src_buf, merged.src_offset, dst_buf, merged.dst_offset, merged.size);
				merged = next;
			}
			++j;
		}
		enc->copyFromBuffer(src_buf, merged.src_offset, dst_buf, merged.dst_offset, merged.size);
	}
	if (encoder_already_compute) {
		_end_blit();
		_fence_wait_current_level = true;
		compute_begin_pass();
	}
}

bool MDCommandBuffer::wave_status_gather(
		RDD::BufferID p_dst_status_buffer,
		uint64_t p_dst_slot_byte_offset,
		uint64_t p_wave_exec_seq,
		uint32_t p_fault_count,
		uint32_t p_gate_count,
		uint32_t p_count_count,
		VectorView<RDD::WaveStatusGatherDesc> p_gathers,
		RDD::WaveCompletionCallback p_completion_callback,
		void *p_completion_userdata) {
	bool gpu_header_written = false;
	if (p_dst_status_buffer.id != 0 &&
			sync_mode == RDM::SyncMode::Barriers &&
			device_driver->get_device_properties().features.supports_gpu_address) {
		MTL::ComputePipelineState *pso = device_driver->get_status_gather_reduce_pipeline();
		const RDM::BufferInfo *dst_info = (const RDM::BufferInfo *)p_dst_status_buffer.id;
		MTL::Buffer *dst_mtl = dst_info ? dst_info->buffer.get() : nullptr;
		if (likely(pso != nullptr && dst_mtl != nullptr && dst_info->gpu_address != 0u)) {
			struct StatusGatherGpuDesc {
				uint64_t src_addr;
				uint32_t dst_byte_offset;
				uint32_t byte_size;
				uint32_t flags; // bit0=or_fault, bit1=aligned4
				uint32_t pad0;
			};
			struct StatusGatherHeaderParams {
				uint64_t wave_exec_seq;
				uint32_t desc_count;
				uint32_t fault_count;
				uint32_t gate_count;
				uint32_t count_count;
			};
			static_assert(sizeof(StatusGatherGpuDesc) == 24, "StatusGatherGpuDesc must match MSL struct size");
			static_assert(sizeof(StatusGatherHeaderParams) == 24, "StatusGatherHeaderParams must match MSL struct size");

			thread_local LocalVector<StatusGatherGpuDesc> tls_descs;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_reads;
			tls_descs.clear();
			tls_non_heap_reads.clear();

			const uint32_t count = p_gathers.size();
			tls_descs.reserve(count);
			bool can_gpu_gather = true;
			MTL::Buffer *last_non_heap_read = nullptr;
			for (uint32_t i = 0; i < count; ++i) {
				const RDD::WaveStatusGatherDesc &g = p_gathers[i];
				if (unlikely(!g.source.id || g.byte_size == 0u)) {
					continue;
				}
				const RDM::BufferInfo *src_info = (const RDM::BufferInfo *)g.source.id;
				MTL::Buffer *src_mtl = src_info->buffer.get();
				const uint64_t src_base = src_info->gpu_address;
				if (unlikely(!src_mtl || src_base == 0u)) {
					can_gpu_gather = false;
					break;
				}
				if (unlikely(!src_info->allocation.is_valid() && src_mtl != last_non_heap_read)) {
					bool seen = false;
					for (uint32_t ni = 0; ni < tls_non_heap_reads.size(); ++ni) {
						if (tls_non_heap_reads[ni] == src_mtl) {
							seen = true;
							break;
						}
					}
					if (!seen) {
						tls_non_heap_reads.push_back(src_mtl);
					}
					last_non_heap_read = src_mtl;
				}
				const uint64_t s_addr = src_base + g.src_byte_offset;
				const uint32_t aligned4 = (((s_addr | uint64_t(g.dst_byte_offset) | uint64_t(g.byte_size)) & 3ull) == 0ull) ? 2u : 0u;
				const uint32_t flags = (g.or_fault ? 1u : 0u) | aligned4;
				tls_descs.push_back({ s_addr, g.dst_byte_offset, g.byte_size, flags, 0u });
			}

			if (likely(can_gpu_gather)) {
				const uint32_t total_descs = tls_descs.size();
				MDRingBuffer::Allocation alloc;
				bool alloc_ok = true;
				if (total_descs > 0u) {
					const uint32_t desc_bytes = total_descs * uint32_t(sizeof(StatusGatherGpuDesc));
					alloc = _scratch.allocate(desc_bytes);
					alloc_ok = alloc.is_valid();
					if (likely(alloc_ok)) {
						memcpy(alloc.ptr, tls_descs.ptr(), desc_bytes);
					}
				}
				if (likely(alloc_ok)) {
					const bool encoder_was_open = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);
					compute_begin_pass();
					MTL::ComputeCommandEncoder *enc = compute.encoder.get();
					if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
						_encode_residency(enc);
					}
					if (unlikely(!tls_non_heap_reads.is_empty())) {
						enc->useResources((const MTL::Resource *const *)tls_non_heap_reads.ptr(), tls_non_heap_reads.size(), MTL::ResourceUsageRead);
					}
					if (unlikely(!dst_info->allocation.is_valid())) {
						enc->useResource(dst_mtl, MTL::ResourceUsageWrite);
					}
					if (encoder_was_open) {
						_compute_emit_buffer_barrier_if_needed(enc);
					}
					StatusGatherHeaderParams params;
					params.wave_exec_seq = p_wave_exec_seq;
					params.desc_count = total_descs;
					params.fault_count = p_fault_count;
					params.gate_count = p_gate_count;
					params.count_count = p_count_count;

					enc->setComputePipelineState(pso);
					if (total_descs > 0u) {
						enc->setBuffer(alloc.buffer, alloc.offset, 0);
					} else {
						enc->setBuffer(dst_mtl, p_dst_slot_byte_offset, 0);
					}
					enc->setBuffer(dst_mtl, p_dst_slot_byte_offset, 1);
					enc->setBytes(&params, sizeof(StatusGatherHeaderParams), 2);
					const uint32_t max_tg = MIN(256u, uint32_t(pso->maxTotalThreadsPerThreadgroup()));
					uint32_t tg = 1u;
					while ((tg << 1u) <= max_tg) {
						tg <<= 1u;
					}
					enc->dispatchThreadgroups(MTL::Size(1, 1, 1), MTL::Size(tg, 1, 1));
					compute.barrier_since_last_compute_write = false;
					enc->memoryBarrier(MTL::BarrierScopeBuffers);
					compute.barrier_since_last_compute_write = true;

					compute.pipeline = nullptr;
					compute.current_pipeline_writes_texture = false;
					compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
					compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
					push_constant_binding = MetalPushConstantBinding();
					push_constant_data_len = 0;
					compute.mark_uniforms_dirty();
					memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
					memset(compute.bound_arg_offsets, 0, sizeof(compute.bound_arg_offsets));
					compute.last_push_binding = UINT32_MAX;
					binding_cache.clear();
					gpu_header_written = true;
				}
			}
		}
	}

	if (!gpu_header_written && p_dst_status_buffer.id != 0 && p_gathers.size() > 0u) {
		thread_local LocalVector<RDD::BufferBatchCopy> tls_copies;
		tls_copies.clear();
		tls_copies.reserve(p_gathers.size());
		for (uint32_t i = 0; i < p_gathers.size(); ++i) {
			const RDD::WaveStatusGatherDesc &g = p_gathers[i];
			if (!g.source.id || g.byte_size == 0u) {
				continue;
			}
			RDD::BufferBatchCopy c;
			c.source = g.source;
			c.destination = p_dst_status_buffer;
			c.region = { g.src_byte_offset, p_dst_slot_byte_offset + uint64_t(g.dst_byte_offset), uint64_t(g.byte_size) };
			tls_copies.push_back(c);
		}
		if (!tls_copies.is_empty()) {
			copy_buffer_batch(VectorView(tls_copies.ptr(), tls_copies.size()));
		}
	}

	if (p_completion_callback != nullptr) {
		pending_wave_completions.push_back({ p_completion_callback, p_completion_userdata, p_wave_exec_seq, gpu_header_written });
		return true;
	}
	return false;
}

bool MDCommandBuffer::wave_status_gather_batch(
		VectorView<RDD::WaveStatusGatherBatchItem> p_items,
		VectorView<RDD::WaveStatusGatherDesc> p_all_gathers) {
	const uint32_t item_count = p_items.size();
	if (item_count == 0u) {
		return true;
	}
	if (item_count == 1u) {
		const RDD::WaveStatusGatherBatchItem &item = p_items[0];
		const RDD::WaveStatusGatherDesc *desc_ptr = (item.desc_count > 0u && item.desc_offset <= p_all_gathers.size() && item.desc_count <= p_all_gathers.size() - item.desc_offset)
				? (p_all_gathers.ptr() + item.desc_offset)
				: nullptr;
		const uint32_t desc_cnt = desc_ptr != nullptr ? item.desc_count : 0u;
		const bool took = wave_status_gather(
				item.dst_status_buffer,
				item.dst_slot_byte_offset,
				item.wave_exec_seq,
				item.fault_count,
				item.gate_count,
				item.count_count,
				VectorView<RDD::WaveStatusGatherDesc>(desc_ptr, desc_cnt),
				item.completion_callback,
				item.completion_userdata);
		if (!took && item.completion_callback != nullptr) {
			item.completion_callback(item.completion_userdata, item.wave_exec_seq, false, false);
		}
		return true;
	}

	thread_local LocalVector<uint8_t> tls_item_gpu_written;
	tls_item_gpu_written.resize(item_count);
	memset(tls_item_gpu_written.ptr(), 0, item_count);

	if (sync_mode == RDM::SyncMode::Barriers &&
			device_driver->get_device_properties().features.supports_gpu_address) {
		MTL::ComputePipelineState *pso = device_driver->get_status_gather_reduce_batch_pipeline();
		if (likely(pso != nullptr)) {
			struct StatusGatherGpuDesc {
				uint64_t src_addr;
				uint32_t dst_byte_offset;
				uint32_t byte_size;
				uint32_t flags; // bit0=or_fault, bit1=aligned4
				uint32_t pad0;
			};
			struct StatusGatherBatchWaveHeader {
				uint64_t dst_addr;
				uint64_t wave_exec_seq;
				uint32_t desc_offset;
				uint32_t desc_count;
				uint32_t fault_count;
				uint32_t gate_count;
				uint32_t count_count;
				uint32_t pad0;
			};
			static_assert(sizeof(StatusGatherGpuDesc) == 24, "StatusGatherGpuDesc must match MSL struct size");
			static_assert(sizeof(StatusGatherBatchWaveHeader) == 40, "StatusGatherBatchWaveHeader must match MSL struct size");

			thread_local LocalVector<StatusGatherBatchWaveHeader> tls_waves;
			thread_local LocalVector<uint32_t> tls_wave_item_indices;
			thread_local LocalVector<StatusGatherGpuDesc> tls_descs;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_reads;
			thread_local LocalVector<MTL::Buffer *> tls_non_heap_writes;
			tls_waves.clear();
			tls_wave_item_indices.clear();
			tls_descs.clear();
			tls_non_heap_reads.clear();
			tls_non_heap_writes.clear();
			tls_waves.reserve(item_count);
			tls_wave_item_indices.reserve(item_count);
			tls_descs.reserve(p_all_gathers.size());

			MTL::Buffer *last_non_heap_read = nullptr;
			MTL::Buffer *last_non_heap_write = nullptr;
			auto record_non_heap = [](LocalVector<MTL::Buffer *> &r_list, MTL::Buffer *&r_last, MTL::Buffer *p_buf) {
				if (unlikely(p_buf != r_last)) {
					bool seen = false;
					for (uint32_t ni = 0; ni < r_list.size(); ++ni) {
						if (r_list[ni] == p_buf) {
							seen = true;
							break;
						}
					}
					if (!seen) {
						r_list.push_back(p_buf);
					}
					r_last = p_buf;
				}
			};

			uint32_t max_descs_per_wave = 0u;
			for (uint32_t wi = 0; wi < item_count; ++wi) {
				const RDD::WaveStatusGatherBatchItem &item = p_items[wi];
				if (item.dst_status_buffer.id == 0) {
					continue;
				}
				const RDM::BufferInfo *dst_info = (const RDM::BufferInfo *)item.dst_status_buffer.id;
				MTL::Buffer *dst_mtl = dst_info ? dst_info->buffer.get() : nullptr;
				if (unlikely(dst_mtl == nullptr || dst_info->gpu_address == 0u)) {
					continue;
				}
				const uint64_t dst_slot_addr = dst_info->gpu_address + item.dst_slot_byte_offset;
				if (unlikely((dst_slot_addr & 7ull) != 0ull)) {
					continue;
				}
				if (unlikely(item.desc_count > 0u && (item.desc_offset > p_all_gathers.size() || item.desc_count > p_all_gathers.size() - item.desc_offset))) {
					continue;
				}
				const uint32_t desc_start = tls_descs.size();
				bool can_gpu_wave = true;
				for (uint32_t di = 0; di < item.desc_count; ++di) {
					const RDD::WaveStatusGatherDesc &g = p_all_gathers[item.desc_offset + di];
					if (unlikely(!g.source.id || g.byte_size == 0u)) {
						continue;
					}
					const RDM::BufferInfo *src_info = (const RDM::BufferInfo *)g.source.id;
					MTL::Buffer *src_mtl = src_info ? src_info->buffer.get() : nullptr;
					const uint64_t src_base = src_info ? src_info->gpu_address : 0ull;
					if (unlikely(!src_mtl || src_base == 0ull)) {
						can_gpu_wave = false;
						break;
					}
					if (unlikely(!src_info->allocation.is_valid())) {
						record_non_heap(tls_non_heap_reads, last_non_heap_read, src_mtl);
					}
					const uint64_t s_addr = src_base + g.src_byte_offset;
					const uint32_t aligned4 = (((s_addr | (dst_slot_addr + uint64_t(g.dst_byte_offset)) | uint64_t(g.byte_size)) & 3ull) == 0ull) ? 2u : 0u;
					const uint32_t flags = (g.or_fault ? 1u : 0u) | aligned4;
					tls_descs.push_back({ s_addr, g.dst_byte_offset, g.byte_size, flags, 0u });
				}
				if (unlikely(!can_gpu_wave)) {
					tls_descs.resize(desc_start);
					continue;
				}
				if (unlikely(!dst_info->allocation.is_valid())) {
					record_non_heap(tls_non_heap_writes, last_non_heap_write, dst_mtl);
				}
				const uint32_t wave_desc_count = tls_descs.size() - desc_start;
				if (wave_desc_count > max_descs_per_wave) {
					max_descs_per_wave = wave_desc_count;
				}
				tls_waves.push_back({
						dst_slot_addr,
						item.wave_exec_seq,
						desc_start,
						wave_desc_count,
						item.fault_count,
						item.gate_count,
						item.count_count,
						0u,
				});
				tls_wave_item_indices.push_back(wi);
			}

			const uint32_t gpu_wave_count = tls_waves.size();
			if (gpu_wave_count > 0u) {
				const uint64_t waves_bytes64 = uint64_t(gpu_wave_count) * uint64_t(sizeof(StatusGatherBatchWaveHeader));
				const uint32_t total_descs = tls_descs.size();
				const uint64_t descs_bytes64 = uint64_t(total_descs) * uint64_t(sizeof(StatusGatherGpuDesc));
				if (likely(waves_bytes64 <= MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE &&
							descs_bytes64 <= MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE)) {
					MDRingBuffer::Allocation waves_alloc = _scratch.allocate(uint32_t(waves_bytes64));
					MDRingBuffer::Allocation descs_alloc;
					bool alloc_ok = waves_alloc.is_valid();
					if (likely(alloc_ok)) {
						memcpy(waves_alloc.ptr, tls_waves.ptr(), size_t(waves_bytes64));
						if (total_descs > 0u) {
							descs_alloc = _scratch.allocate(uint32_t(descs_bytes64));
							alloc_ok = descs_alloc.is_valid();
							if (likely(alloc_ok)) {
								memcpy(descs_alloc.ptr, tls_descs.ptr(), size_t(descs_bytes64));
							}
						}
					}
					if (likely(alloc_ok)) {
						const bool encoder_was_open = (type == MDCommandBufferStateType::Compute && compute.encoder.get() != nullptr);
						compute_begin_pass();
						MTL::ComputeCommandEncoder *enc = compute.encoder.get();
						if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
							_encode_residency(enc);
						}
						if (unlikely(!tls_non_heap_reads.is_empty())) {
							enc->useResources((const MTL::Resource *const *)tls_non_heap_reads.ptr(), tls_non_heap_reads.size(), MTL::ResourceUsageRead);
						}
						if (unlikely(!tls_non_heap_writes.is_empty())) {
							enc->useResources((const MTL::Resource *const *)tls_non_heap_writes.ptr(), tls_non_heap_writes.size(), MTL::ResourceUsageWrite);
						}
						if (encoder_was_open) {
							_compute_emit_buffer_barrier_if_needed(enc);
						}

						enc->setComputePipelineState(pso);
						enc->setBuffer(waves_alloc.buffer, waves_alloc.offset, 0);
						if (total_descs > 0u) {
							enc->setBuffer(descs_alloc.buffer, descs_alloc.offset, 1);
						} else {
							enc->setBuffer(waves_alloc.buffer, waves_alloc.offset, 1);
						}
						enc->setBytes(&gpu_wave_count, sizeof(uint32_t), 2);

						const uint32_t max_tg = MIN(256u, uint32_t(pso->maxTotalThreadsPerThreadgroup()));
						uint32_t target_tg = 32u;
						while (target_tg < max_descs_per_wave && (target_tg << 1u) <= max_tg) {
							target_tg <<= 1u;
						}
						uint32_t tg = 1u;
						while ((tg << 1u) <= MIN(target_tg, max_tg)) {
							tg <<= 1u;
						}
						enc->dispatchThreadgroups(MTL::Size(gpu_wave_count, 1, 1), MTL::Size(tg, 1, 1));
						compute.barrier_since_last_compute_write = false;
						enc->memoryBarrier(MTL::BarrierScopeBuffers);
						compute.barrier_since_last_compute_write = true;

						compute.pipeline = nullptr;
						compute.current_pipeline_writes_texture = false;
						compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
						compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
						push_constant_binding = MetalPushConstantBinding();
						push_constant_data_len = 0;
						compute.mark_uniforms_dirty();
						memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
						memset(compute.bound_arg_offsets, 0, sizeof(compute.bound_arg_offsets));
						compute.last_push_binding = UINT32_MAX;
						binding_cache.clear();

						for (uint32_t k = 0; k < gpu_wave_count; ++k) {
							tls_item_gpu_written[tls_wave_item_indices[k]] = 1u;
						}
					}
				}
			}
		}
	}

	// Fallback copy path for any item whose status gather did not run on GPU.
	thread_local LocalVector<RDD::BufferBatchCopy> tls_fallback_copies;
	tls_fallback_copies.clear();
	for (uint32_t wi = 0; wi < item_count; ++wi) {
		if (tls_item_gpu_written[wi] != 0u) {
			continue;
		}
		const RDD::WaveStatusGatherBatchItem &item = p_items[wi];
		if (item.dst_status_buffer.id == 0 || item.desc_count == 0u ||
				item.desc_offset > p_all_gathers.size() || item.desc_count > p_all_gathers.size() - item.desc_offset) {
			continue;
		}
		for (uint32_t di = 0; di < item.desc_count; ++di) {
			const RDD::WaveStatusGatherDesc &g = p_all_gathers[item.desc_offset + di];
			if (!g.source.id || g.byte_size == 0u) {
				continue;
			}
			RDD::BufferBatchCopy c;
			c.source = g.source;
			c.destination = item.dst_status_buffer;
			c.region = { g.src_byte_offset, item.dst_slot_byte_offset + uint64_t(g.dst_byte_offset), uint64_t(g.byte_size) };
			tls_fallback_copies.push_back(c);
		}
	}
	if (!tls_fallback_copies.is_empty()) {
		copy_buffer_batch(VectorView(tls_fallback_copies.ptr(), tls_fallback_copies.size()));
	}

	for (uint32_t wi = 0; wi < item_count; ++wi) {
		const RDD::WaveStatusGatherBatchItem &item = p_items[wi];
		if (item.completion_callback != nullptr) {
			pending_wave_completions.push_back({ item.completion_callback, item.completion_userdata, item.wave_exec_seq, tls_item_gpu_written[wi] != 0u });
		}
	}
	return true;
}

void MDCommandBuffer::particles_external_guard_fused_batch(VectorView<RDD::ParticlesExternalGuardFusedDesc> p_descs, bool p_any_host_visible_dst) {
	(void)p_any_host_visible_dst;
	const uint32_t total_count = p_descs.size();
	if (unlikely(total_count == 0u)) {
		return;
	}
	if (unlikely(sync_mode != RDM::SyncMode::Barriers || !device_driver->get_device_properties().features.supports_gpu_address)) {
		ERR_FAIL_MSG("Metal 3 particles external guard fused batch requires Barriers mode and GPU address support.");
	}
	MTL::ComputePipelineState *pso = device_driver->get_particles_external_guard_fused_batch_pipeline();
	ERR_FAIL_NULL_MSG(pso, "Metal 3 particles external guard fused batch pipeline is unavailable.");

	static_assert(sizeof(RDD::ParticlesExternalGuardFusedDesc) == 144, "ParticlesExternalGuardFusedDesc must match MSL GuardFusedDesc size");
	constexpr uint32_t MAX_DESCS_PER_CHUNK = MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE / uint32_t(sizeof(RDD::ParticlesExternalGuardFusedDesc));
	static_assert(MAX_DESCS_PER_CHUNK > 0u, "MDRingBuffer::MAX_SINGLE_ALLOCATION_SIZE must hold at least one guard descriptor");

	struct ChunkAlloc {
		MDRingBuffer::Allocation alloc;
		uint32_t count = 0;
	};
	thread_local LocalVector<ChunkAlloc> tls_chunks;
	tls_chunks.clear();
	for (uint32_t off = 0u; off < total_count; off += MAX_DESCS_PER_CHUNK) {
		const uint32_t cnt = MIN(MAX_DESCS_PER_CHUNK, total_count - off);
		const uint32_t bytes = cnt * uint32_t(sizeof(RDD::ParticlesExternalGuardFusedDesc));
		MDRingBuffer::Allocation alloc = _scratch.allocate(bytes);
		if (unlikely(!alloc.is_valid())) {
			ERR_FAIL_MSG("Metal 3 ring buffer allocation failed for particles external guard fused batch.");
		}
		memcpy(alloc.ptr, p_descs.ptr() + off, bytes);
		tls_chunks.push_back({ alloc, cnt });
	}

	compute_begin_pass();
	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
		_encode_residency(enc);
	}
	enc->setComputePipelineState(pso);
	const uint32_t tg_x = MAX(1u, MIN(64u, uint32_t(pso->maxTotalThreadsPerThreadgroup())));
	for (uint32_t ci = 0u; ci < tls_chunks.size(); ++ci) {
		const ChunkAlloc &chunk = tls_chunks[ci];
		enc->setBuffer(chunk.alloc.buffer, chunk.alloc.offset, 0);
		enc->setBytes(&chunk.count, sizeof(uint32_t), 1);
		enc->dispatchThreadgroups(MTL::Size((chunk.count + tg_x - 1u) / tg_x, 1, 1), MTL::Size(tg_x, 1, 1));
	}
	compute.barrier_since_last_compute_write = false;

	compute.pipeline = nullptr;
	compute.current_pipeline_writes_texture = false;
	compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
	compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
	push_constant_binding = MetalPushConstantBinding();
	push_constant_data_len = 0;
	compute.uniform_sets.clear();
	compute.uniform_set_mask = 0;
	compute.dynamic_offsets = 0;
	compute.dirty.clear_flag(ComputeState::DIRTY_UNIFORMS);
	memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
	memset(compute.bound_arg_offsets, 0, sizeof(compute.bound_arg_offsets));
	compute.last_push_binding = UINT32_MAX;
	compute.last_push_len = 0;
	binding_cache.clear();
}

void MDCommandBuffer::copy_texture(RDD::TextureID p_src_texture, RDD::TextureID p_dst_texture, VectorView<RDD::TextureCopyRegion> p_regions) {
	MTL::Texture *src = rid::get<RDM::TextureInfo>(p_src_texture)->texture.get();
	MTL::Texture *dst = rid::get<RDM::TextureInfo>(p_dst_texture)->texture.get();

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();
	PixelFormats &pf = device_driver->get_pixel_formats();

	MTL::PixelFormat src_fmt = src->pixelFormat();
	bool src_is_compressed = pf.getFormatType(src_fmt) == MTLFormatType::Compressed;
	MTL::PixelFormat dst_fmt = dst->pixelFormat();
	bool dst_is_compressed = pf.getFormatType(dst_fmt) == MTLFormatType::Compressed;

	// Validate copy.
	if (src->sampleCount() != dst->sampleCount() || pf.getBytesPerBlock(src_fmt) != pf.getBytesPerBlock(dst_fmt)) {
		ERR_FAIL_MSG("Cannot copy between incompatible pixel formats, such as formats of different pixel sizes, or between images with different sample counts.");
	}

	// If source and destination have different formats and at least one is compressed, a temporary buffer is required.
	bool need_tmp_buffer = (src_fmt != dst_fmt) && (src_is_compressed || dst_is_compressed);
	if (need_tmp_buffer) {
		ERR_FAIL_MSG("not implemented: copy with intermediate buffer");
	}

	NS::SharedPtr<MTL::Texture> src_view;
	if (src_fmt != dst_fmt) {
		src_view = NS::TransferPtr(src->newTextureView(dst_fmt));
		src = src_view.get();
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		RDD::TextureCopyRegion region = p_regions[i];

		MTL::Size extent = MTLSizeFromVector3i(region.size);

		// If copies can be performed using direct texture-texture copying, do so.
		uint32_t src_level = region.src_subresources.mipmap;
		uint32_t src_base_layer = region.src_subresources.base_layer;
		MTL::Size src_extent = mipmapLevelSizeFromTexture(src, src_level);
		uint32_t dst_level = region.dst_subresources.mipmap;
		uint32_t dst_base_layer = region.dst_subresources.base_layer;
		MTL::Size dst_extent = mipmapLevelSizeFromTexture(dst, dst_level);

		// All layers may be copied at once, if the extent completely covers both images.
		if (src_extent == extent && dst_extent == extent) {
			enc->copyFromTexture(src, src_base_layer, src_level,
					dst, dst_base_layer, dst_level,
					region.src_subresources.layer_count, 1);
		} else {
			MTL::Origin src_origin = MTLOriginFromVector3i(region.src_offset);
			MTL::Size src_size = clampMTLSize(extent, src_origin, src_extent);
			uint32_t layer_count = 0;
			if ((src->textureType() == MTL::TextureType3D) != (dst->textureType() == MTL::TextureType3D)) {
				// In the case, the number of layers to copy is in extent.depth. Use that value,
				// then clamp the depth, so we don't try to copy more than Metal will allow.
				layer_count = extent.depth;
				src_size.depth = 1;
			} else {
				layer_count = region.src_subresources.layer_count;
			}
			MTL::Origin dst_origin = MTLOriginFromVector3i(region.dst_offset);

			for (uint32_t layer = 0; layer < layer_count; layer++) {
				// We can copy between a 3D and a 2D image easily. Just copy between
				// one slice of the 2D image and one plane of the 3D image at a time.
				if ((src->textureType() == MTL::TextureType3D) == (dst->textureType() == MTL::TextureType3D)) {
					enc->copyFromTexture(src, src_base_layer + layer, src_level, src_origin, src_size,
							dst, dst_base_layer + layer, dst_level, dst_origin);
				} else if (src->textureType() == MTL::TextureType3D) {
					enc->copyFromTexture(src, src_base_layer, src_level,
							MTL::Origin(src_origin.x, src_origin.y, src_origin.z + layer), src_size,
							dst, dst_base_layer + layer, dst_level, dst_origin);
				} else {
					DEV_ASSERT(dst->textureType() == MTL::TextureType3D);
					enc->copyFromTexture(src, src_base_layer + layer, src_level, src_origin, src_size,
							dst, dst_base_layer, dst_level,
							MTL::Origin(dst_origin.x, dst_origin.y, dst_origin.z + layer));
				}
			}
		}
	}
}

void MDCommandBuffer::copy_buffer_to_texture(RDD::BufferID p_src_buffer, RDD::TextureID p_dst_texture, VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	_copy_texture_buffer(CopySource::Buffer, p_dst_texture, p_src_buffer, p_regions);
}

void MDCommandBuffer::copy_texture_to_buffer(RDD::TextureID p_src_texture, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	_copy_texture_buffer(CopySource::Texture, p_src_texture, p_dst_buffer, p_regions);
}

void MDCommandBuffer::_copy_texture_buffer(CopySource p_source,
		RDD::TextureID p_texture,
		RDD::BufferID p_buffer,
		VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	const RDM::BufferInfo *buffer = (const RDM::BufferInfo *)p_buffer.id;
	MTL::Texture *texture = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();

	PixelFormats &pf = device_driver->get_pixel_formats();
	MTL::PixelFormat mtlPixFmt = texture->pixelFormat();

	MTL::BlitOption options = MTL::BlitOptionNone;
	if (pf.isPVRTCFormat(mtlPixFmt)) {
		options |= MTL::BlitOptionRowLinearPVRTC;
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		RDD::BufferTextureCopyRegion region = p_regions[i];

		uint32_t mip_level = region.texture_subresource.mipmap;
		MTL::Origin txt_origin = MTL::Origin(region.texture_offset.x, region.texture_offset.y, region.texture_offset.z);
		MTL::Size src_extent = mipmapLevelSizeFromTexture(texture, mip_level);
		MTL::Size txt_size = clampMTLSize(MTL::Size(region.texture_region_size.x, region.texture_region_size.y, region.texture_region_size.z),
				txt_origin,
				src_extent);

		uint32_t buffImgWd = region.texture_region_size.x;
		uint32_t buffImgHt = region.texture_region_size.y;

		NS::UInteger bytesPerRow = pf.getBytesPerRow(mtlPixFmt, buffImgWd);
		NS::UInteger bytesPerImg = pf.getBytesPerLayer(mtlPixFmt, bytesPerRow, buffImgHt);

		MTL::BlitOption blit_options = options;

		if (pf.isDepthFormat(mtlPixFmt) && pf.isStencilFormat(mtlPixFmt)) {
			// Don't reduce depths of 32-bit depth/stencil formats.
			if (region.texture_subresource.aspect == RDD::TEXTURE_ASPECT_DEPTH) {
				if (pf.getBytesPerTexel(mtlPixFmt) != 4) {
					bytesPerRow -= buffImgWd;
					bytesPerImg -= buffImgWd * buffImgHt;
				}
				blit_options |= MTL::BlitOptionDepthFromDepthStencil;
			} else if (region.texture_subresource.aspect == RDD::TEXTURE_ASPECT_STENCIL) {
				// The stencil component is always 1 byte per pixel.
				bytesPerRow = buffImgWd;
				bytesPerImg = buffImgWd * buffImgHt;
				blit_options |= MTL::BlitOptionStencilFromDepthStencil;
			}
		}

		if (region.row_pitch) {
			bytesPerRow = region.row_pitch;
			bytesPerImg = pf.getBytesPerLayer(mtlPixFmt, bytesPerRow, buffImgHt);
		}
		if (!isArrayTexture(texture->textureType()) && texture->textureType() != MTL::TextureType3D) {
			bytesPerImg = 0;
		}

		if (p_source == CopySource::Buffer) {
			enc->copyFromBuffer(buffer->buffer.get(), region.buffer_offset,
					bytesPerRow, bytesPerImg, txt_size,
					texture, region.texture_subresource.layer, mip_level, txt_origin, blit_options);
		} else {
			enc->copyFromTexture(texture, region.texture_subresource.layer, mip_level,
					txt_origin, txt_size,
					buffer->buffer.get(), region.buffer_offset,
					bytesPerRow, bytesPerImg, blit_options);
		}
	}
}

MTL::RenderCommandEncoder *MDCommandBuffer::get_new_render_encoder_with_descriptor(MTL::RenderPassDescriptor *p_desc) {
	switch (type) {
		case MDCommandBufferStateType::None:
			break;
		case MDCommandBufferStateType::Render:
			render_end_pass();
			break;
		case MDCommandBufferStateType::InlineRender:
			_end_inline_render();
			break;
		case MDCommandBufferStateType::Compute:
			_end_compute_dispatch();
			break;
		case MDCommandBufferStateType::Blit:
			_end_blit();
			break;
	}

	MTL::RenderCommandEncoder *enc = command_buffer()->renderCommandEncoder(p_desc);
	_encode_residency(enc);
	_fence_wait(enc);
	return enc;
}

#pragma mark - Render Commands

void MDCommandBuffer::render_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	if (uint32_t new_size = p_first_set_index + p_set_count; render.uniform_sets.size() < new_size) {
		uint32_t s = render.uniform_sets.size();
		render.uniform_sets.resize(new_size);
		// Set intermediate values to null.
		std::fill(&render.uniform_sets[s], render.uniform_sets.end().operator->(), nullptr);
	}

	const MDShader *shader = (const MDShader *)p_shader.id;
	DynamicOffsetLayout layout = shader->dynamic_offset_layout;

	// Clear bits for sets being bound, then OR new values.
	for (uint32_t i = 0; i < p_set_count && render.dynamic_offsets != 0; i++) {
		uint32_t set_index = p_first_set_index + i;
		uint32_t count = layout.get_count(set_index);
		if (count > 0) {
			uint32_t shift = layout.get_offset_index_shift(set_index);
			uint32_t mask = ((1u << (count * 4u)) - 1u) << shift;
			render.dynamic_offsets &= ~mask; // Clear this set's bits
		}
	}
	render.dynamic_offsets |= p_dynamic_offsets;

	for (size_t i = 0; i < p_set_count; ++i) {
		MDUniformSet *set = (MDUniformSet *)(p_uniform_sets[i].id);

		uint32_t index = p_first_set_index + i;
		if (render.uniform_sets[index] != set || layout.get_count(index) > 0) {
			render.dirty.set_flag(RenderState::DIRTY_UNIFORMS);
			render.uniform_set_mask |= 1ULL << index;
			render.uniform_sets[index] = set;
		}
	}
}

void MDCommandBuffer::render_clear_attachments(VectorView<RDD::AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	const MDSubpass &subpass = render.get_subpass();

	uint32_t vertex_count = p_rects.size() * 6 * subpass.view_count;
	simd::float4 *vertices = ALLOCA_ARRAY(simd::float4, vertex_count);
	simd::float4 clear_colors[ClearAttKey::ATTACHMENT_COUNT];

	Size2i size = render.frameBuffer->size;
	Rect2i render_area = render.clip_to_render_area({ { 0, 0 }, size });
	size = Size2i(render_area.position.x + render_area.size.width, render_area.position.y + render_area.size.height);
	_populate_vertices(vertices, size, p_rects);

	ClearAttKey key;
	key.sample_count = render.pass->get_sample_count();
	if (subpass.view_count > 1) {
		key.enable_layered_rendering();
	}

	float depth_value = 0;
	uint32_t stencil_value = 0;

	// Pre-populate active attachment pixel formats on the encoder so the clear pipeline
	// matches the MTLRenderPassDescriptor even when clearing a subset of attachments.
	if (render.pass->is_tile_fused) {
		for (uint32_t idx = 0; idx < render.pass->attachments.size(); idx++) {
			const MDAttachment &att = render.pass->attachments[idx];
			if (att.getFirstUseSubpassIndex() != UINT32_MAX && (att.type & MDAttachmentType::Color) && att.metal_color_slot < ClearAttKey::COLOR_COUNT) {
				key.set_color_format_readonly(att.metal_color_slot, att.format);
			}
		}
	} else {
		for (uint32_t i = 0; i < subpass.color_references.size() && i < ClearAttKey::COLOR_COUNT; i++) {
			uint32_t idx = subpass.color_references[i].attachment;
			if (idx != RDD::AttachmentReference::UNUSED) {
				key.set_color_format_readonly(i, render.pass->attachments[idx].format);
			}
		}
	}

	for (uint32_t i = 0; i < p_attachment_clears.size(); i++) {
		const RDD::AttachmentClear &attClear = p_attachment_clears[i];
		uint32_t attachment_index;
		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
			attachment_index = attClear.color_attachment;
		} else {
			attachment_index = render.pass->is_tile_fused ? render.pass->fused_depth_stencil_attachment : subpass.depth_stencil_reference.attachment;
		}

		const MDAttachment &mda = render.pass->attachments[attachment_index];
		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
			uint32_t slot = render.pass->is_tile_fused ? mda.metal_color_slot : attachment_index;
			if (slot < ClearAttKey::COLOR_COUNT) {
				key.set_color_format(slot, mda.format);
				clear_colors[slot] = simd_make_float4(
						attClear.value.color.r,
						attClear.value.color.g,
						attClear.value.color.b,
						attClear.value.color.a);
			}
		}

		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT)) {
			key.set_depth_format(mda.format);
			depth_value = attClear.value.depth;
		}

		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT)) {
			key.set_stencil_format(mda.format);
			stencil_value = attClear.value.stencil;
		}
	}
	clear_colors[ClearAttKey::DEPTH_INDEX] = simd_make_float4(depth_value);

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	MDResourceCache &cache = device_driver->get_resource_cache();

	enc->pushDebugGroup(MTLSTR("ClearAttachments"));
	enc->setRenderPipelineState(cache.get_clear_render_pipeline_state(key, nullptr));

	MDRenderPipeline::RasterState clear_state = render.encoder_raster;
	clear_state.depth_stencil = cache.get_depth_stencil_state(key.is_depth_enabled(), key.is_stencil_enabled());
	clear_state.cull_mode = MTL::CullModeNone;
	clear_state.fill_mode = MTL::TriangleFillModeFill;
	clear_state.depth_bias = MDRenderPipeline::RasterState::DepthBias();
	clear_state.stencil.enabled = true;
	clear_state.stencil.front_reference = stencil_value;
	clear_state.stencil.back_reference = stencil_value;
	clear_state.apply(enc, render.encoder_raster);

	enc->setViewport(MTL::Viewport{ 0, 0, (double)size.width, (double)size.height, 0.0, 1.0 });
	enc->setScissorRect(MTL::ScissorRect{ 0, 0, (NS::UInteger)size.width, (NS::UInteger)size.height });

	enc->setVertexBytes(clear_colors, sizeof(clear_colors), 0);
	if (key.has_color_attachment()) {
		enc->setFragmentBytes(clear_colors, sizeof(clear_colors), 0);
	}
	enc->setVertexBytes(vertices, vertex_count * sizeof(vertices[0]), device_driver->get_metal_buffer_index_for_vertex_attribute_binding(VERT_CONTENT_BUFFER_INDEX));

	enc->drawPrimitives(MTL::PrimitiveTypeTriangle, (NS::UInteger)0, vertex_count);
	enc->popDebugGroup();

	render.dirty.set_flag((RenderState::DirtyFlag)(RenderState::DIRTY_PIPELINE | RenderState::DIRTY_RASTER | RenderState::DIRTY_VIEWPORT | RenderState::DIRTY_SCISSOR));
	binding_cache.clear();
	render.clear_arg_buffer_cache();
	render.bound_arg_buffers[0] = nullptr;
	if (render.last_push_binding == 0) {
		render.last_push_binding = UINT32_MAX;
		render.last_push_stages = 0;
	}
	render.invalidate_vertex_range(device_driver->get_metal_buffer_index_for_vertex_attribute_binding(VERT_CONTENT_BUFFER_INDEX), 1u);
	render.mark_uniforms_dirty({ 0 }); // Mark index 0 dirty, if there is already a binding for index 0.
	render.mark_viewport_dirty();
	render.mark_scissors_dirty();
	render.mark_vertex_dirty();
}

void MDCommandBuffer::_render_set_dirty_state() {
	_render_bind_uniform_sets();

	if (render.dirty.has_flag(RenderState::DIRTY_PUSH)) {
		if (push_constant_binding.is_valid()) {
			const uint32_t slot = push_constant_binding.get_binding();
			const bool has_frag = (render.pipeline == nullptr || render.pipeline->has_fragment);
			const uint32_t effective_stages = has_frag
					? push_constant_binding.value
					: (push_constant_binding.value & ~MetalPushConstantBinding::stage_bit(RDD::SHADER_STAGE_FRAGMENT));
			const bool same_push = render.last_push_binding == slot &&
					render.last_push_stages == effective_stages &&
					render.last_push_len == push_constant_data_len &&
					(push_constant_data_len == 0 || memcmp(render.last_push_data, push_constant_data, push_constant_data_len) == 0);
			if (!same_push) {
				const bool prev_had_slot = (render.last_push_binding == slot);
				if (push_constant_binding.has(RDD::SHADER_STAGE_VERTEX)) {
					render.encoder->setVertexBytes(push_constant_data, push_constant_data_len, slot);
					render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_VERTEX].invalidate_buffer(slot);
				}
				if (has_frag && push_constant_binding.has(RDD::SHADER_STAGE_FRAGMENT)) {
					render.encoder->setFragmentBytes(push_constant_data, push_constant_data_len, slot);
					render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_FRAGMENT].invalidate_buffer(slot);
				}
				render.last_push_binding = slot;
				render.last_push_stages = effective_stages;
				render.last_push_len = push_constant_data_len;
				if (push_constant_data_len > 0) {
					memcpy(render.last_push_data, push_constant_data, push_constant_data_len);
				}
				if (!prev_had_slot) {
					if (slot < RenderState::MAX_CACHED_ARG_SETS) {
						render.bound_arg_buffers[slot] = nullptr;
					}
					if (slot < render.uniform_sets.size()) {
						render.uniform_sets[slot] = nullptr;
					}
					binding_cache.invalidate_buffer(slot);
				}
			}
		}
	}

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		uint32_t view_range[2] = { 0, subpass.view_count };
		render.encoder->setVertexBytes(view_range, sizeof(view_range), VIEW_MASK_BUFFER_INDEX);
		render.encoder->setFragmentBytes(view_range, sizeof(view_range), VIEW_MASK_BUFFER_INDEX);
		binding_cache.invalidate_buffer(VIEW_MASK_BUFFER_INDEX);
		render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_VERTEX].invalidate_buffer(VIEW_MASK_BUFFER_INDEX);
		render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_FRAGMENT].invalidate_buffer(VIEW_MASK_BUFFER_INDEX);
		if (VIEW_MASK_BUFFER_INDEX < RenderState::MAX_CACHED_ARG_SETS) {
			render.bound_arg_buffers[VIEW_MASK_BUFFER_INDEX] = nullptr;
		}
		if (VIEW_MASK_BUFFER_INDEX < render.uniform_sets.size()) {
			render.uniform_sets[VIEW_MASK_BUFFER_INDEX] = nullptr;
		}
		if (render.last_push_binding == VIEW_MASK_BUFFER_INDEX) {
			render.last_push_binding = UINT32_MAX;
			render.last_push_stages = 0;
		}
	}

	if (render.dirty.has_flag(RenderState::DIRTY_PIPELINE)) {
		render.encoder->setRenderPipelineState(render.pipeline->state.get());
#ifdef IOS_ENABLED
		if (!render.encoder->label() && QAMetal::totals.calls != 0) {
			char label[144];
			QAMetal::consume(label);
			render.encoder->setLabel(NS::String::string(label, NS::UTF8StringEncoding));
		}
#endif
	}

	if (render.dirty.has_flag(RenderState::DIRTY_VIEWPORT)) {
		render.encoder->setViewports(reinterpret_cast<const MTL::Viewport *>(render.viewports.ptr()), render.viewports.size());
	}

	if (render.dirty.has_flag(RenderState::DIRTY_RASTER)) {
		if (render.raster_state.blend.enabled && render.blend_constants.has_value()) {
			render.raster_state.blend.set_color(*render.blend_constants);
		}
		render.raster_state.apply(render.encoder.get(), render.encoder_raster);
	}

	if (render.dirty.has_flag(RenderState::DIRTY_SCISSOR) && !render.scissors.is_empty()) {
		size_t len = render.scissors.size();
		MTL::ScissorRect *rects = ALLOCA_ARRAY(MTL::ScissorRect, len);
		for (size_t i = 0; i < len; i++) {
			rects[i] = render.clip_to_render_area(render.scissors[i]);
		}
		render.encoder->setScissorRects(rects, len);
	}

	if (render.dirty.has_flag(RenderState::DIRTY_VERTEX)) {
		uint32_t p_binding_count = render.vertex_buffers.size();
		if (p_binding_count > 0) {
			uint32_t first = device_driver->get_metal_buffer_index_for_vertex_attribute_binding(p_binding_count - 1);
			render.encoder->setVertexBuffers(render.vertex_buffers.ptr(), render.vertex_offsets.ptr(), NS::Range(first, p_binding_count));
			render.invalidate_vertex_range(first, p_binding_count);
		}
	}

	if (sync_mode == RDM::SyncMode::HazardTracking) {
		render.resource_tracker.encode(render.encoder.get());
	} else if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
		// Re-encode heaps if _scratch or a background loader grew the allocator mid-pass.
		_encode_residency(render.encoder.get());
	}

	render.dirty.clear();
}

void ResourceTracker::merge_from(const ::ResourceUsageMap &p_from) {
	for (const KeyValue<StageResourceUsage, ::ResourceVector> &keyval : p_from) {
		ResourceVector *resources = _current.getptr(keyval.key);
		if (resources == nullptr) {
			resources = &_current.insert(keyval.key, ResourceVector())->value;
		}
		resources->reserve(resources->size() + keyval.value.size());

		MTL::Resource *const *keyval_ptr = (MTL::Resource *const *)(void *)keyval.value.ptr();

		// Helper to check if a resource needs to be added based on previous usage.
		auto should_add_resource = [this, usage = keyval.key](MTL::Resource *res) -> bool {
			ResourceUsageEntry *existing = _previous.getptr(res);
			if (existing == nullptr) {
				_previous.insert(res, usage);
				return true;
			}
			if (existing->usage != usage) {
				existing->usage |= usage;
				return true;
			}
			return false;
		};

		// 2-way merge of sorted resource lists.
		uint32_t i = 0, j = 0;
		while (i < resources->size() && j < keyval.value.size()) {
			MTL::Resource *current_res = resources->ptr()[i];
			MTL::Resource *new_res = keyval_ptr[j];

			if (current_res < new_res) {
				i++;
			} else if (current_res > new_res) {
				if (should_add_resource(new_res)) {
					resources->insert(i, new_res);
					i++;
				}
				j++;
			} else {
				i++;
				j++;
			}
		}

		// Append any remaining resources from the input.
		for (; j < keyval.value.size(); j++) {
			if (should_add_resource(keyval_ptr[j])) {
				resources->push_back(keyval_ptr[j]);
			}
		}
	}
}

void ResourceTracker::encode(MTL::RenderCommandEncoder *p_enc) {
	for (const KeyValue<StageResourceUsage, ResourceVector> &keyval : _current) {
		if (keyval.value.is_empty()) {
			continue;
		}

		MTL::ResourceUsage vert_usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_VERTEX);
		MTL::ResourceUsage frag_usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_FRAGMENT);
		const MTL::Resource **resources = (const MTL::Resource **)(void *)keyval.value.ptr();
		NS::UInteger count = keyval.value.size();
		if (vert_usage == frag_usage) {
			p_enc->useResources(resources, count, vert_usage, MTL::RenderStageVertex | MTL::RenderStageFragment);
		} else {
			if (vert_usage != 0) {
				p_enc->useResources(resources, count, vert_usage, MTL::RenderStageVertex);
			}
			if (frag_usage != 0) {
				p_enc->useResources(resources, count, frag_usage, MTL::RenderStageFragment);
			}
		}
	}

	// Keep the keys for now and clear the vectors to reduce churn.
	for (KeyValue<StageResourceUsage, ResourceVector> &v : _current) {
		v.value.clear();
	}
}

void ResourceTracker::encode(MTL::ComputeCommandEncoder *p_enc) {
	for (const KeyValue<StageResourceUsage, ResourceVector> &keyval : _current) {
		if (keyval.value.is_empty()) {
			continue;
		}
		MTL::ResourceUsage usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_COMPUTE);
		if (usage != 0) {
			const MTL::Resource **resources = (const MTL::Resource **)(void *)keyval.value.ptr();
			p_enc->useResources(resources, keyval.value.size(), usage);
		}
	}

	// Keep the keys for now and clear the vectors to reduce churn.
	for (KeyValue<StageResourceUsage, ResourceVector> &v : _current) {
		v.value.clear();
	}
}

void ResourceTracker::reset() {
	// Keep the keys for now, as they are likely to be used repeatedly.
	for (KeyValue<MTL::Resource *, ResourceUsageEntry> &v : _previous) {
		if (v.value.usage == ResourceUnused) {
			v.value.unused++;
			if (v.value.unused >= RESOURCE_UNUSED_CLEANUP_COUNT) {
				_scratch.push_back(v.key);
			}
		} else {
			v.value = ResourceUnused;
			v.value.unused = 0;
		}
	}

	// Clear up resources that weren't used for the last pass.
	for (MTL::Resource *res : _scratch) {
		_previous.erase(res);
	}
	_scratch.clear();
}

void MDCommandBuffer::_render_bind_uniform_sets() {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	if (!render.dirty.has_flag(RenderState::DIRTY_UNIFORMS)) {
		return;
	}

	render.dirty.clear_flag(RenderState::DIRTY_UNIFORMS);
	uint64_t set_uniforms = render.uniform_set_mask;
	render.uniform_set_mask = 0;

	MDRenderShader *shader = render.pipeline->shader;
	const uint32_t dynamic_offsets = render.dynamic_offsets;
	const uint32_t shader_set_count = uint32_t(shader->sets.size());

	if (likely(shader->uses_argument_buffers)) {
		MTL::RenderCommandEncoder *enc = render.encoder.get();
		MTL::Buffer *batch_bufs[RenderState::MAX_CACHED_ARG_SETS];
		NS::UInteger batch_offs[RenderState::MAX_CACHED_ARG_SETS];
		uint32_t run_start = UINT32_MAX;
		uint32_t run_len = 0u;
		auto flush_arg_run = [&]() {
			if (run_len == 1u) {
				enc->setVertexBuffer(batch_bufs[0], batch_offs[0], run_start);
				enc->setFragmentBuffer(batch_bufs[0], batch_offs[0], run_start);
			} else if (run_len > 1u) {
				const NS::Range r(run_start, run_len);
				enc->setVertexBuffers(batch_bufs, batch_offs, r);
				enc->setFragmentBuffers(batch_bufs, batch_offs, r);
			}
			run_len = 0u;
		};

		while (set_uniforms != 0) {
			uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
			set_uniforms &= (set_uniforms - 1);
			MDUniformSet *set = render.uniform_sets[index];
			if (set == nullptr || index >= shader_set_count) {
				continue;
			}
			const UniformSet &shader_set = shader->sets[index];
			if (likely(shader_set.dynamic_uniforms.is_empty() && index < RenderState::MAX_CACHED_ARG_SETS)) {
				if (unlikely(sync_mode == RDM::SyncMode::HazardTracking)) {
					render.resource_tracker.merge_from(set->usage_to_resources);
				}
				MTL::Buffer *arg_buf = set->arg_buffer_mtl();
				const uint32_t arg_off = set->arg_buffer_offset;
				if (unlikely(arg_buf != nullptr && shader_set.buffer_sizes.resource_count != 0 &&
							(sync_mode == RDM::SyncMode::HazardTracking ||
									(set->arg_arena_bucket == UINT16_MAX ? set->arg_buffer.allocation.kind == MetalAllocation::Kind::INVALID : arg_buf->heap() == nullptr)))) {
					enc->useResource(arg_buf, MTL::ResourceUsageRead);
				}
				if (render.bound_arg_buffers[index] != arg_buf || render.bound_arg_offsets[index] != arg_off) {
					render.bound_arg_buffers[index] = arg_buf;
					render.bound_arg_offsets[index] = arg_off;
					if (index == render.last_push_binding) {
						render.last_push_binding = UINT32_MAX;
					}
					if (run_len > 0u && index != run_start + run_len) {
						flush_arg_run();
					}
					if (run_len == 0u) {
						run_start = index;
					}
					batch_bufs[run_len] = arg_buf;
					batch_offs[run_len] = arg_off;
					++run_len;
				}
			} else {
				flush_arg_run();
				_bind_uniforms_argument_buffers(set, shader, index, dynamic_offsets);
			}
		}
		flush_arg_run();
	} else {
		while (set_uniforms != 0) {
			uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
			set_uniforms &= (set_uniforms - 1);
			MDUniformSet *set = render.uniform_sets[index];
			if (set == nullptr || index >= shader_set_count) {
				continue;
			}
			render.invalidate_encoder_bindings();
			DirectEncoder de(render.encoder.get(), binding_cache, DirectEncoder::RENDER);
			_bind_uniforms_direct(set, shader, de, index, dynamic_offsets);
		}
	}
}

void MDCommandBuffer::render_begin_pass(RDD::RenderPassID p_render_pass, RDD::FramebufferID p_frameBuffer, RDD::CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RDD::RenderPassClearValue> p_clear_values) {
	DEV_ASSERT(command_buffer());
	end();

	MDRenderPass *pass = (MDRenderPass *)(p_render_pass.id);
	MDFrameBuffer *fb = (MDFrameBuffer *)(p_frameBuffer.id);

	type = MDCommandBufferStateType::Render;
	render.pass = pass;
	render.current_subpass = nullptr;
	render.render_area = p_rect;
	render.clear_values.resize(p_clear_values.size());
	for (uint32_t i = 0; i < p_clear_values.size(); i++) {
		render.clear_values[i] = p_clear_values[i];
	}
	// Full-framebuffer passes and tile-fused DRS multipass pipelines (where pixels outside
	// [0, width) x [0, height) are unused backing-RT slack) can use hardware LoadActionClear.
	// Non-fused partial sub-regions on shared atlases (e.g. directional shadow scroll strips)
	// must use LoadActionLoad + exact ClearAttachments to preserve adjacent pixels in shared TBDR tiles.
	render.is_rendering_entire_area = (p_rect.position == Point2i(0, 0)) && (p_rect.size == fb->size || pass->is_tile_fused);
	render.frameBuffer = fb;
	render_next_subpass();
}

void MDCommandBuffer::render_next_subpass() {
	DEV_ASSERT(command_buffer());

	const MDRenderPass &pass = *render.pass;
	MDSubpass *prev_subpass = render.current_subpass;
	if (pass.is_tile_fused && prev_subpass != nullptr) {
		render.current_subpass = prev_subpass + 1;
		render.dirty.set_flag(RenderState::DIRTY_PIPELINE);
		render.dirty.set_flag(RenderState::DIRTY_RASTER);
		// Clear any aliased transient color attachment whose lifetime begins in this subpass.
		const MDSubpass &next_sp = *render.current_subpass;
		uint32_t alias_clear_count = 0;
		RDD::AttachmentClear alias_clears[MAX_COLOR_ATTACHMENT_COUNT];
		for (uint32_t idx = 0; idx < pass.attachments.size() && alias_clear_count < MAX_COLOR_ATTACHMENT_COUNT; idx++) {
			const MDAttachment &att = pass.attachments[idx];
			if (att.metal_color_slot_aliased && att.metal_color_slot != UINT32_MAX && att.isFirstUseOf(next_sp) && att.shouldClear(next_sp, false)) {
				alias_clears[alias_clear_count++] = { .aspect = RDD::TEXTURE_ASPECT_COLOR_BIT, .color_attachment = idx, .value = render.clear_values[idx] };
			}
		}
		if (alias_clear_count > 0) {
			render_clear_attachments(VectorView(alias_clears, alias_clear_count), { render.render_area });
		}
		return;
	}

	if (prev_subpass != nullptr) {
		_end_render_pass();
		// The closed encoder updated F_cur, and this subpass depends on it.
		_fence_wait_current_level = true;
	}

	render.current_subpass = (prev_subpass == nullptr)
			? &render.pass->subpasses[0]
			: prev_subpass + 1;

	const MDFrameBuffer &fb = *render.frameBuffer;
	const MDSubpass &subpass = render.get_subpass();

	if (!render.reusable_rpd) {
		render.reusable_rpd = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());
	} else {
		MTL::RenderPassDescriptor *prev = render.reusable_rpd.get();
		uint32_t prev_mask = render.reusable_rpd_color_mask;
		while (prev_mask != 0u) {
			const uint32_t slot = uint32_t(__builtin_ctz(prev_mask));
			prev_mask &= prev_mask - 1u;
			MTL::RenderPassColorAttachmentDescriptor *ca = prev->colorAttachments()->object(slot);
			ca->setTexture(nullptr);
			ca->setResolveTexture(nullptr);
			ca->setLoadAction(MTL::LoadActionDontCare);
			ca->setStoreAction(MTL::StoreActionDontCare);
		}
		if (render.reusable_rpd_has_depth) {
			MTL::RenderPassDepthAttachmentDescriptor *da = prev->depthAttachment();
			da->setTexture(nullptr);
			da->setResolveTexture(nullptr);
			da->setLoadAction(MTL::LoadActionDontCare);
			da->setStoreAction(MTL::StoreActionDontCare);
		}
		if (render.reusable_rpd_has_stencil) {
			MTL::RenderPassStencilAttachmentDescriptor *sa = prev->stencilAttachment();
			sa->setTexture(nullptr);
			sa->setResolveTexture(nullptr);
			sa->setLoadAction(MTL::LoadActionDontCare);
			sa->setStoreAction(MTL::StoreActionDontCare);
		}
		prev->setRenderTargetArrayLength(0);
		prev->setRasterizationRateMap(nullptr);
		prev->setDefaultRasterSampleCount(0);
	}
	render.reusable_rpd_color_mask = 0;
	render.reusable_rpd_has_depth = false;
	render.reusable_rpd_has_stencil = false;
	MTL::RenderPassDescriptor *desc = render.reusable_rpd.get();

	if (subpass.view_count > 1) {
		desc->setRenderTargetArrayLength(subpass.view_count);
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	uint32_t attachmentCount = 0;
	if (pass.is_tile_fused) {
		for (uint32_t idx = 0; idx < pass.attachments.size(); idx++) {
			const MDAttachment &attachment = pass.attachments[idx];
			if (attachment.getFirstUseSubpassIndex() == UINT32_MAX || !(attachment.type & MDAttachmentType::Color)) {
				continue;
			}
			const uint32_t slot = attachment.metal_color_slot;
			if (slot == UINT32_MAX || attachment.metal_color_slot_aliased) {
				continue;
			}

			attachmentCount += 1;
			render.reusable_rpd_color_mask |= (1u << slot);
			MTL::RenderPassColorAttachmentDescriptor *ca = desc->colorAttachments()->object(slot);
			MTL::Texture *tex = fb.get_texture(idx);
			ERR_FAIL_NULL_MSG(tex, "Frame buffer color texture is null.");

			const MDSubpass &first_sp = pass.subpasses[attachment.getFirstUseSubpassIndex()];
			const MDSubpass &last_sp = pass.subpasses[attachment.getLastUseSubpassIndex()];
			uint32_t resolveIdx = RDD::AttachmentReference::UNUSED;
			if (!last_sp.resolve_references.is_empty()) {
				for (uint32_t c = 0; c < last_sp.color_references.size() && c < last_sp.resolve_references.size(); c++) {
					if (last_sp.color_references[c].attachment == idx) {
						resolveIdx = last_sp.resolve_references[c].attachment;
						break;
					}
				}
			}
			bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
			bool can_resolve = true;
			if (has_resolve) {
				MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
				can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
				if (can_resolve) {
					ca->setResolveTexture(resolve_tex);
				} else {
					CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
				}
			}

			ca->setTexture(tex);
			const bool is_memoryless = tex->storageMode() == MTL::StorageModeMemoryless;
			MTL::LoadAction load = render.is_rendering_entire_area ? attachment.loadAction : MTL::LoadActionLoad;
			if (is_memoryless && load == MTL::LoadActionLoad) {
				load = MTL::LoadActionDontCare;
			}
			ca->setLoadAction(load);
			if (is_memoryless) {
				ca->setStoreAction((has_resolve && can_resolve) ? MTL::StoreActionMultisampleResolve : MTL::StoreActionDontCare);
			} else {
				ca->setStoreAction(attachment.getMTLStoreAction(last_sp, render.is_rendering_entire_area, has_resolve, can_resolve, false));
			}
			if (load == MTL::LoadActionClear && attachment.shouldClear(first_sp, false)) {
				Color clearColor = render.clear_values[idx].color;
				ca->setClearColor(MTL::ClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a));
			}
		}

		if (pass.fused_depth_stencil_attachment != RDD::AttachmentReference::UNUSED) {
			attachmentCount += 1;
			const uint32_t idx = pass.fused_depth_stencil_attachment;
			const MDAttachment &attachment = pass.attachments[idx];
			const MDSubpass &first_sp = pass.subpasses[attachment.getFirstUseSubpassIndex()];
			const MDSubpass &last_sp = pass.subpasses[attachment.getLastUseSubpassIndex()];
			MTL::Texture *tex = fb.get_texture(idx);
			ERR_FAIL_NULL_MSG(tex, "Frame buffer depth / stencil texture is null.");
			const bool is_memoryless = tex->storageMode() == MTL::StorageModeMemoryless;

			if (attachment.type & MDAttachmentType::Depth) {
				render.reusable_rpd_has_depth = true;
				MTL::RenderPassDepthAttachmentDescriptor *da = desc->depthAttachment();
				uint32_t resolveIdx = last_sp.depth_resolve_reference.attachment;
				bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
				bool can_resolve = true;
				if (has_resolve) {
					MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
					can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
					if (can_resolve) {
						da->setResolveTexture(resolve_tex);
					} else {
						CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
					}
				}
				da->setTexture(tex);
				MTL::LoadAction load = render.is_rendering_entire_area ? attachment.loadAction : MTL::LoadActionLoad;
				if (is_memoryless && load == MTL::LoadActionLoad) {
					load = MTL::LoadActionDontCare;
				}
				da->setLoadAction(load);
				if (is_memoryless) {
					da->setStoreAction((has_resolve && can_resolve) ? MTL::StoreActionMultisampleResolve : MTL::StoreActionDontCare);
				} else {
					da->setStoreAction(attachment.getMTLStoreAction(last_sp, render.is_rendering_entire_area, has_resolve, can_resolve, false));
				}
				if (load == MTL::LoadActionClear && attachment.shouldClear(first_sp, false)) {
					da->setClearDepth(render.clear_values[idx].depth);
				}
			}

			if (attachment.type & MDAttachmentType::Stencil) {
				render.reusable_rpd_has_stencil = true;
				MTL::RenderPassStencilAttachmentDescriptor *sa = desc->stencilAttachment();
				sa->setTexture(tex);
				MTL::LoadAction load = render.is_rendering_entire_area ? attachment.stencilLoadAction : MTL::LoadActionLoad;
				if (is_memoryless && load == MTL::LoadActionLoad) {
					load = MTL::LoadActionDontCare;
				}
				sa->setLoadAction(load);
				if (is_memoryless) {
					sa->setStoreAction(MTL::StoreActionDontCare);
				} else {
					sa->setStoreAction(attachment.getMTLStoreAction(last_sp, render.is_rendering_entire_area, false, false, true));
				}
				if (load == MTL::LoadActionClear && attachment.shouldClear(first_sp, true)) {
					sa->setClearStencil(render.clear_values[idx].stencil);
				}
			}
		}
	} else {
		for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
			uint32_t idx = subpass.color_references[i].attachment;
			if (idx == RDD::AttachmentReference::UNUSED) {
				continue;
			}

			attachmentCount += 1;
			render.reusable_rpd_color_mask |= (1u << i);
			MTL::RenderPassColorAttachmentDescriptor *ca = desc->colorAttachments()->object(i);

			uint32_t resolveIdx = subpass.resolve_references.is_empty() ? RDD::AttachmentReference::UNUSED : subpass.resolve_references[i].attachment;
			bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
			bool can_resolve = true;
			if (resolveIdx != RDD::AttachmentReference::UNUSED) {
				MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
				can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
				if (can_resolve) {
					ca->setResolveTexture(resolve_tex);
				} else {
					CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
				}
			}

			const MDAttachment &attachment = pass.attachments[idx];

			MTL::Texture *tex = fb.get_texture(idx);
			ERR_FAIL_NULL_MSG(tex, "Frame buffer color texture is null.");

			if ((attachment.type & MDAttachmentType::Color)) {
				if (attachment.configureDescriptor(ca, pf, subpass, tex, render.is_rendering_entire_area, has_resolve, can_resolve, false)) {
					Color clearColor = render.clear_values[idx].color;
					ca->setClearColor(MTL::ClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a));
				}
			}
		}

		if (subpass.depth_stencil_reference.attachment != RDD::AttachmentReference::UNUSED) {
			attachmentCount += 1;
			uint32_t idx = subpass.depth_stencil_reference.attachment;
			const MDAttachment &attachment = pass.attachments[idx];
			MTL::Texture *tex = fb.get_texture(idx);
			ERR_FAIL_NULL_MSG(tex, "Frame buffer depth / stencil texture is null.");
			if (attachment.type & MDAttachmentType::Depth) {
				render.reusable_rpd_has_depth = true;
				MTL::RenderPassDepthAttachmentDescriptor *da = desc->depthAttachment();

				uint32_t resolveIdx = subpass.depth_resolve_reference.attachment;
				bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
				bool can_resolve = true;
				if (has_resolve) {
					MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
					can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
					if (can_resolve) {
						da->setResolveTexture(resolve_tex);
					} else {
						CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
					}
				}

				if (attachment.configureDescriptor(da, pf, subpass, tex, render.is_rendering_entire_area, has_resolve, can_resolve, false)) {
					da->setClearDepth(render.clear_values[idx].depth);
				}
			}

			if (attachment.type & MDAttachmentType::Stencil) {
				render.reusable_rpd_has_stencil = true;
				MTL::RenderPassStencilAttachmentDescriptor *sa = desc->stencilAttachment();
				if (attachment.configureDescriptor(sa, pf, subpass, tex, render.is_rendering_entire_area, false, false, true)) {
					sa->setClearStencil(render.clear_values[idx].stencil);
				}
			}
		}
	}

	desc->setRasterizationRateMap(fb.rasterization_rate_map);
	desc->setRenderTargetWidth(MAX((NS::UInteger)MIN(render.render_area.position.x + render.render_area.size.width, fb.size.width), 1u));
	desc->setRenderTargetHeight(MAX((NS::UInteger)MIN(render.render_area.position.y + render.render_area.size.height, fb.size.height), 1u));

	if (attachmentCount == 0) {
		// If there are no attachments, delay the creation of the encoder,
		// so we can use a matching sample count for the pipeline, by setting
		// the defaultRasterSampleCount from the pipeline's sample count.
		NS::SharedPtr<MTL::RenderPassDescriptor> delayed_desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());
		if (subpass.view_count > 1) {
			delayed_desc->setRenderTargetArrayLength(subpass.view_count);
		}
		delayed_desc->setRasterizationRateMap(fb.rasterization_rate_map);
		delayed_desc->setRenderTargetWidth(desc->renderTargetWidth());
		delayed_desc->setRenderTargetHeight(desc->renderTargetHeight());
		render.desc = delayed_desc;
	} else {
		render.encoder = NS::RetainPtr(command_buffer()->renderCommandEncoder(desc));
		render.clear_arg_buffer_cache();
		render.encoder_raster = MDRenderPipeline::RasterState();
		render.invalidate_encoder_bindings();
		_encode_residency(render.encoder.get());
		_fence_wait(render.encoder.get());

		if (!render.is_rendering_entire_area) {
			_render_clear_render_area();
		}
		// With a new encoder, all state is dirty.
		render.dirty.set_flag(RenderState::DIRTY_ALL);
	}
}

void MDCommandBuffer::render_draw(uint32_t p_vertex_count,
		uint32_t p_instance_count,
		uint32_t p_base_vertex,
		uint32_t p_first_instance) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		p_instance_count *= subpass.view_count;
	}

	DEV_ASSERT(render.dirty == 0);

	MTL::RenderCommandEncoder *enc = render.encoder.get();
	enc->drawPrimitives(render.pipeline->raster_state.render_primitive, p_base_vertex, p_vertex_count, p_instance_count, p_first_instance);
}

void MDCommandBuffer::render_bind_vertex_buffers(uint32_t p_binding_count, const RDD::BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	const uint32_t prev_count = render.vertex_buffers.size();
	render.vertex_buffers.resize(p_binding_count);
	render.vertex_offsets.resize(p_binding_count);

	// Are the existing buffer bindings the same? Metal assigns bindings in
	// descending order (first = 30 - (p_binding_count - 1)), so any count change
	// shifts the physical slot of every element and must rebind MTL::Buffer*s.
	bool same = (prev_count == p_binding_count) && !render.dirty.has_flag(RenderState::DIRTY_VERTEX);

	// Reverse the buffers, as their bindings are assigned in descending order.
	for (uint32_t i = 0; i < p_binding_count; i += 1) {
		const RenderingDeviceDriverMetal::BufferInfo *buf_info = (const RenderingDeviceDriverMetal::BufferInfo *)p_buffers[p_binding_count - i - 1].id;

		NS::UInteger dynamic_offset = 0;
		if (buf_info->is_dynamic()) {
			const MetalBufferDynamicInfo *dyn_buf = (const MetalBufferDynamicInfo *)buf_info;
			uint64_t frame_idx = p_dynamic_offsets & 0x3;
			p_dynamic_offsets >>= 2;
			dynamic_offset = frame_idx * dyn_buf->size_bytes;
		}
		if (render.vertex_buffers[i] != buf_info->buffer.get()) {
			render.vertex_buffers[i] = buf_info->buffer.get();
			same = false;
		}

		render.vertex_offsets[i] = dynamic_offset + p_offsets[p_binding_count - i - 1];
	}

	if (render.encoder) {
		uint32_t first = device_driver->get_metal_buffer_index_for_vertex_attribute_binding(p_binding_count - 1);
		if (same) {
			NS::UInteger *offset_ptr = render.vertex_offsets.ptr();
			for (uint32_t i = first; i < first + p_binding_count; i++) {
				render.encoder->setVertexBufferOffset(*offset_ptr, i);
				offset_ptr++;
			}
		} else {
			render.encoder->setVertexBuffers(render.vertex_buffers.ptr(), render.vertex_offsets.ptr(), NS::Range(first, p_binding_count));
		}
		render.invalidate_vertex_range(first, p_binding_count);
		render.dirty.clear_flag(RenderState::DIRTY_VERTEX);
	} else {
		render.dirty.set_flag(RenderState::DIRTY_VERTEX);
	}
}

void MDCommandBuffer::render_bind_index_buffer(RDD::BufferID p_buffer, RDD::IndexBufferFormat p_format, uint64_t p_offset) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	const RenderingDeviceDriverMetal::BufferInfo *buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_buffer.id;

	render.index_buffer = buffer->buffer.get();
	render.index_type = p_format == RDD::IndexBufferFormat::INDEX_BUFFER_FORMAT_UINT16 ? MTL::IndexTypeUInt16 : MTL::IndexTypeUInt32;
	render.index_offset = p_offset;
}

void MDCommandBuffer::render_draw_indexed(uint32_t p_index_count,
		uint32_t p_instance_count,
		uint32_t p_first_index,
		int32_t p_vertex_offset,
		uint32_t p_first_instance) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		p_instance_count *= subpass.view_count;
	}

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	uint32_t index_offset = render.index_offset;
	index_offset += p_first_index * (render.index_type == MTL::IndexTypeUInt16 ? sizeof(uint16_t) : sizeof(uint32_t));

	enc->drawIndexedPrimitives(render.pipeline->raster_state.render_primitive, p_index_count, render.index_type, render.index_buffer, index_offset, p_instance_count, p_vertex_offset, p_first_instance);
}

void MDCommandBuffer::render_draw_indexed_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	const RenderingDeviceDriverMetal::BufferInfo *indirect_buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;
	NS::UInteger indirect_offset = p_offset;

	for (uint32_t i = 0; i < p_draw_count; i++) {
		enc->drawIndexedPrimitives(render.pipeline->raster_state.render_primitive, render.index_type, render.index_buffer, render.index_offset, indirect_buffer->buffer.get(), indirect_offset);
		indirect_offset += p_stride;
	}
}

void MDCommandBuffer::render_draw_indexed_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("not implemented");
}

void MDCommandBuffer::render_draw_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	const RenderingDeviceDriverMetal::BufferInfo *indirect_buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;
	NS::UInteger indirect_offset = p_offset;

	for (uint32_t i = 0; i < p_draw_count; i++) {
		enc->drawPrimitives(render.pipeline->raster_state.render_primitive, indirect_buffer->buffer.get(), indirect_offset);
		indirect_offset += p_stride;
	}
}

void MDCommandBuffer::render_draw_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("not implemented");
}

void MDCommandBuffer::render_end_pass() {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	_pop_active_encoder_labels();
	_fence_update(render.encoder.get());
	render.end_encoding();
	_active_encoder_heaps_generation = 0;
	render.reset();
	reset();
}

#pragma mark - RenderState

void MDCommandBuffer::RenderState::reset() {
	clear_arg_buffer_cache();
	encoder_raster = MDRenderPipeline::RasterState();
	pass = nullptr;
	frameBuffer = nullptr;
	pipeline = nullptr;
	current_subpass = nullptr;
	render_area = {};
	is_rendering_entire_area = false;
	desc.reset();
	encoder.reset();
	index_buffer = nullptr;
	index_type = MTL::IndexTypeUInt16;
	dirty = DIRTY_NONE;
	uniform_sets.clear();
	dynamic_offsets = 0;
	uniform_set_mask = 0;
	clear_values.clear();
	viewports.clear();
	scissors.clear();
	blend_constants.reset();
	bzero(vertex_buffers.ptr(), sizeof(MTL::Buffer *) * vertex_buffers.size());
	vertex_buffers.clear();
	bzero(vertex_offsets.ptr(), sizeof(NS::UInteger) * vertex_offsets.size());
	vertex_offsets.clear();
	invalidate_encoder_bindings();
	resource_tracker.reset();
}

void MDCommandBuffer::RenderState::end_encoding() {
	if (!encoder) {
		return;
	}

	encoder->endEncoding();
	encoder.reset();
}

#pragma mark - ComputeState

void MDCommandBuffer::ComputeState::end_encoding() {
	if (!encoder) {
		return;
	}

	encoder->endEncoding();
	encoder.reset();
	barrier_since_last_compute_write = false;
}

#pragma mark - Compute

void MDCommandBuffer::compute_begin_pass() {
	ERR_FAIL_COND_MSG(type == MDCommandBufferStateType::Render, "Compute pass cannot begin while a render pass is active.");

	if (type == MDCommandBufferStateType::InlineRender) {
		_end_inline_render();
	} else if (type == MDCommandBufferStateType::Blit) {
		_end_blit();
		_fence_wait_current_level = true;
	}

	type = MDCommandBufferStateType::Compute;
	if (!compute.encoder) {
		compute.encoder = NS::RetainPtr(command_buffer()->computeCommandEncoder(MTL::DispatchTypeConcurrent));
		_encode_residency(compute.encoder.get());
		_fence_wait(compute.encoder.get());
		// Fresh encoder has waited on prior level fence and issued 0 dispatches so far.
		compute.barrier_since_last_compute_write = true;
	}
}

void MDCommandBuffer::compute_end_pass() {
	if (type == MDCommandBufferStateType::Compute) {
		_end_compute_dispatch();
	}
}

void MDCommandBuffer::compute_memory_barrier() {
	if (type == MDCommandBufferStateType::Blit) {
		_end_blit();
		_fence_wait_current_level = true;
		compute_begin_pass();
		return;
	}
	if (type == MDCommandBufferStateType::None) {
		return;
	}
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);
	if (compute.encoder) {
		if (!compute.wrote_texture_since_barrier && compute.barrier_since_last_compute_write) {
			return;
		}
		const MTL::BarrierScope scope = compute.wrote_texture_since_barrier
				? (MTL::BarrierScopeBuffers | MTL::BarrierScopeTextures)
				: MTL::BarrierScopeBuffers;
		compute.encoder->memoryBarrier(scope);
		compute.wrote_texture_since_barrier = false;
		compute.barrier_since_last_compute_write = true;
	}
}

void MDCommandBuffer::_compute_set_dirty_state() {
	if (compute.dirty.has_flag(ComputeState::DIRTY_PIPELINE)) {
		if (!compute.encoder) {
			compute.encoder = NS::RetainPtr(command_buffer()->computeCommandEncoder(MTL::DispatchTypeConcurrent));
			_encode_residency(compute.encoder.get());
			_fence_wait(compute.encoder.get());
			compute.barrier_since_last_compute_write = true;
		}
		compute.encoder->setComputePipelineState(compute.pipeline->state.get());
	}

	_compute_bind_uniform_sets();

	if (compute.dirty.has_flag(ComputeState::DIRTY_PUSH)) {
		if (push_constant_binding.has(RDD::SHADER_STAGE_COMPUTE)) {
			const uint32_t slot = push_constant_binding.get_binding();
			const bool same_push = compute.last_push_binding == slot &&
					compute.last_push_len == push_constant_data_len &&
					(push_constant_data_len == 0 || memcmp(compute.last_push_data, push_constant_data, push_constant_data_len) == 0);
			if (!same_push) {
				compute.encoder->setBytes(push_constant_data, push_constant_data_len, slot);
				binding_cache.invalidate_buffer(slot);
				compute.last_push_binding = slot;
				compute.last_push_len = push_constant_data_len;
				if (push_constant_data_len > 0) {
					memcpy(compute.last_push_data, push_constant_data, push_constant_data_len);
				}
				if (slot < ComputeState::MAX_CACHED_ARG_SETS) {
					compute.bound_arg_buffers[slot] = nullptr;
				}
				if (slot < compute.uniform_sets.size()) {
					compute.uniform_sets[slot] = nullptr;
				}
			}
		}
	}

	if (sync_mode == RDM::SyncMode::HazardTracking) {
		compute.resource_tracker.encode(compute.encoder.get());
	} else if (device_driver->get_allocator()->get_heap_generation() != _active_encoder_heaps_generation) {
		_encode_residency(compute.encoder.get());
	}

	compute.dirty.clear();
}

void MDCommandBuffer::_compute_bind_uniform_sets() {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);
	if (!compute.dirty.has_flag(ComputeState::DIRTY_UNIFORMS)) {
		return;
	}

	compute.dirty.clear_flag(ComputeState::DIRTY_UNIFORMS);
	uint64_t set_uniforms = compute.uniform_set_mask;
	compute.uniform_set_mask = 0;

	MDComputeShader *shader = compute.pipeline->shader;
	const uint32_t dynamic_offsets = compute.dynamic_offsets;
	const uint32_t shader_set_count = uint32_t(shader->sets.size());

	if (likely(shader->uses_argument_buffers)) {
		MTL::ComputeCommandEncoder *enc = compute.encoder.get();
		MTL::Buffer *batch_bufs[ComputeState::MAX_CACHED_ARG_SETS];
		NS::UInteger batch_offs[ComputeState::MAX_CACHED_ARG_SETS];
		uint32_t run_start = UINT32_MAX;
		uint32_t run_len = 0u;
		auto flush_arg_run = [&]() {
			if (run_len == 1u) {
				enc->setBuffer(batch_bufs[0], batch_offs[0], run_start);
			} else if (run_len > 1u) {
				enc->setBuffers(batch_bufs, batch_offs, NS::Range(run_start, run_len));
			}
			run_len = 0u;
		};

		while (set_uniforms != 0) {
			uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
			set_uniforms &= (set_uniforms - 1);
			MDUniformSet *set = compute.uniform_sets[index];
			if (set == nullptr || index >= shader_set_count) {
				continue;
			}
			for (MDAccelerationStructure *as : set->acceleration_structures) {
				compute.encoder->useResource(as->resource.get(), MTL::ResourceUsageRead);
				if (!as->children.is_empty()) {
					compute.encoder->useResources(as->children.ptr(), as->children.size(), MTL::ResourceUsageRead);
				}
			}
			const UniformSet &shader_set = shader->sets[index];
			if (likely(shader_set.dynamic_uniforms.is_empty() && index < ComputeState::MAX_CACHED_ARG_SETS)) {
				if (unlikely(sync_mode == RDM::SyncMode::HazardTracking)) {
					compute.resource_tracker.merge_from(set->usage_to_resources);
				}
				MTL::Buffer *arg_buf = set->arg_buffer_mtl();
				const uint32_t arg_off = set->arg_buffer_offset;
				if (unlikely(arg_buf != nullptr && shader_set.buffer_sizes.resource_count != 0 &&
							(sync_mode == RDM::SyncMode::HazardTracking ||
									(set->arg_arena_bucket == UINT16_MAX ? set->arg_buffer.allocation.kind == MetalAllocation::Kind::INVALID : arg_buf->heap() == nullptr)))) {
					enc->useResource(arg_buf, MTL::ResourceUsageRead);
				}
				if (compute.bound_arg_buffers[index] != arg_buf || compute.bound_arg_offsets[index] != arg_off) {
					compute.bound_arg_buffers[index] = arg_buf;
					compute.bound_arg_offsets[index] = arg_off;
					if (index == compute.last_push_binding) {
						compute.last_push_binding = UINT32_MAX;
					}
					if (run_len > 0u && index != run_start + run_len) {
						flush_arg_run();
					}
					if (run_len == 0u) {
						run_start = index;
					}
					batch_bufs[run_len] = arg_buf;
					batch_offs[run_len] = arg_off;
					++run_len;
				}
			} else {
				flush_arg_run();
				_bind_uniforms_argument_buffers_compute(set, shader, index, dynamic_offsets);
			}
		}
		flush_arg_run();
	} else {
		while (set_uniforms != 0) {
			// Find the index of the next set bit.
			uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
			// Clear the set bit.
			set_uniforms &= (set_uniforms - 1);
			MDUniformSet *set = compute.uniform_sets[index];
			if (set == nullptr || index >= shader_set_count) {
				continue;
			}
			for (MDAccelerationStructure *as : set->acceleration_structures) {
				compute.encoder->useResource(as->resource.get(), MTL::ResourceUsageRead);
				if (!as->children.is_empty()) {
					compute.encoder->useResources(as->children.ptr(), as->children.size(), MTL::ResourceUsageRead);
				}
			}
			memset(compute.bound_arg_buffers, 0, sizeof(compute.bound_arg_buffers));
			compute.last_push_binding = UINT32_MAX;
			DirectEncoder de(compute.encoder.get(), binding_cache, DirectEncoder::COMPUTE);
			_bind_uniforms_direct(set, shader, de, index, dynamic_offsets);
		}
	}
}

void MDCommandBuffer::ComputeState::reset() {
	pipeline = nullptr;
	encoder.reset();
	dirty = DIRTY_NONE;
	uniform_sets.clear();
	dynamic_offsets = 0;
	uniform_set_mask = 0;
	memset(bound_arg_buffers, 0, sizeof(bound_arg_buffers));
	memset(bound_arg_offsets, 0, sizeof(bound_arg_offsets));
	last_push_binding = UINT32_MAX;
	last_push_len = 0;
	current_pipeline_writes_texture = false;
	wrote_texture_since_barrier = false;
	barrier_since_last_compute_write = false;
	resource_tracker.reset();
}

void MDCommandBuffer::compute_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	if (uint32_t new_size = p_first_set_index + p_set_count; compute.uniform_sets.size() < new_size) {
		uint32_t s = compute.uniform_sets.size();
		compute.uniform_sets.resize(new_size);
		// Set intermediate values to null.
		std::fill(&compute.uniform_sets[s], compute.uniform_sets.end().operator->(), nullptr);
	}

	const MDShader *shader = (const MDShader *)p_shader.id;
	DynamicOffsetLayout layout = shader->dynamic_offset_layout;

	// Clear bits for sets being bound, then OR new values.
	for (uint32_t i = 0; i < p_set_count && compute.dynamic_offsets != 0; i++) {
		uint32_t set_index = p_first_set_index + i;
		uint32_t count = layout.get_count(set_index);
		if (count > 0) {
			uint32_t shift = layout.get_offset_index_shift(set_index);
			uint32_t mask = ((1u << (count * 4u)) - 1u) << shift;
			compute.dynamic_offsets &= ~mask; // Clear this set's bits
		}
	}
	compute.dynamic_offsets |= p_dynamic_offsets;

	for (size_t i = 0; i < p_set_count; ++i) {
		MDUniformSet *set = (MDUniformSet *)(p_uniform_sets[i].id);

		uint32_t index = p_first_set_index + i;
		if (compute.uniform_sets[index] != set || layout.get_count(index) > 0) {
			compute.dirty.set_flag(ComputeState::DIRTY_UNIFORMS);
			compute.uniform_set_mask |= 1ULL << index;
			compute.uniform_sets[index] = set;
		}
	}
}

void MDCommandBuffer::compute_dispatch(uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_compute_set_dirty_state();

	MTL::Size size = MTL::Size(p_x_groups, p_y_groups, p_z_groups);

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	enc->dispatchThreadgroups(size, compute.pipeline->compute_state.local);
	compute.barrier_since_last_compute_write = false;
	if (compute.current_pipeline_writes_texture) {
		compute.wrote_texture_since_barrier = true;
	}
}

void MDCommandBuffer::compute_dispatch_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_compute_set_dirty_state();

	const RenderingDeviceDriverMetal::BufferInfo *indirectBuffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	enc->dispatchThreadgroups(indirectBuffer->buffer.get(), p_offset, compute.pipeline->compute_state.local);
	compute.barrier_since_last_compute_write = false;
	if (compute.current_pipeline_writes_texture) {
		compute.wrote_texture_since_barrier = true;
	}
}

void MDCommandBuffer::reset() {
	push_constant_binding = MetalPushConstantBinding();
	push_constant_data_len = 0;
	type = MDCommandBufferStateType::None;
	binding_cache.clear();
	_active_encoder_heaps_generation = 0;
}

void MDCommandBuffer::_end_compute_dispatch() {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_pop_active_encoder_labels();
	_fence_update(compute.encoder.get());
	compute.end_encoding();
	_active_encoder_heaps_generation = 0;
	compute.reset();
	reset();
}

void MDCommandBuffer::_set_inline_render_encoder(MTL::RenderCommandEncoder *p_encoder) {
	DEV_ASSERT(p_encoder != nullptr);
	DEV_ASSERT(!render.encoder);
	DEV_ASSERT(!inline_render.encoder);

	type = MDCommandBufferStateType::InlineRender;
	inline_render.encoder = NS::RetainPtr(p_encoder);
}

void MDCommandBuffer::_end_inline_render() {
	DEV_ASSERT(type == MDCommandBufferStateType::InlineRender);

	_pop_active_encoder_labels();
	_fence_update(inline_render.encoder.get());
	inline_render.encoder->endEncoding();
	inline_render.reset();
	reset();
}

void MDCommandBuffer::_end_blit() {
	DEV_ASSERT(type == MDCommandBufferStateType::Blit);

	_pop_active_encoder_labels();
	_fence_update(blit.encoder.get());
	blit.encoder->endEncoding();
	blit.reset();
	reset();
}

MDComputeShader::MDComputeShader(CharString p_name,
		Vector<UniformSet> p_sets,
		bool p_uses_argument_buffers,
		std::shared_ptr<MDLibrary> p_kernel) :
		MDShader(p_name, p_sets, p_uses_argument_buffers), kernel(std::move(p_kernel)) {
}

MDRenderShader::MDRenderShader(CharString p_name,
		Vector<UniformSet> p_sets,
		bool p_needs_view_mask_buffer,
		bool p_uses_argument_buffers,
		std::shared_ptr<MDLibrary> p_vert, std::shared_ptr<MDLibrary> p_frag) :
		MDShader(p_name, p_sets, p_uses_argument_buffers),
		needs_view_mask_buffer(p_needs_view_mask_buffer),
		vert(std::move(p_vert)),
		frag(std::move(p_frag)) {
}

void DirectEncoder::set(MTL::Texture **p_textures, NS::Range p_range) {
	if (cache.update(p_range, p_textures)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexTextures(p_textures, p_range);
				enc->setFragmentTextures(p_textures, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setTextures(p_textures, p_range);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::Buffer **p_buffers, const NS::UInteger *p_offsets, NS::Range p_range) {
	if (cache.update(p_range, p_buffers, p_offsets)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexBuffers(p_buffers, p_offsets, p_range);
				enc->setFragmentBuffers(p_buffers, p_offsets, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setBuffers(p_buffers, p_offsets, p_range);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::Buffer *p_buffer, NS::UInteger p_offset, uint32_t p_index) {
	if (cache.update(p_buffer, p_offset, p_index)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexBuffer(p_buffer, p_offset, p_index);
				enc->setFragmentBuffer(p_buffer, p_offset, p_index);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setBuffer(p_buffer, p_offset, p_index);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::SamplerState **p_samplers, NS::Range p_range) {
	if (cache.update(p_range, p_samplers)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexSamplerStates(p_samplers, p_range);
				enc->setFragmentSamplerStates(p_samplers, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setSamplerStates(p_samplers, p_range);
			} break;
		}
	}
}

GODOT_CLANG_WARNING_PUSH_AND_IGNORE("-Wunguarded-availability-new")

void MDCommandBuffer::_set_arg_buffer(MTL::RenderCommandEncoder *p_enc, const UniformSet &p_shader_set, MTL::Buffer *p_buffer, uint32_t p_offset, uint32_t p_set_index) {
	if (p_shader_set.active_stages.has_flag(RDD::SHADER_STAGE_VERTEX_BIT) &&
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_VERTEX].update(p_buffer, p_offset, p_set_index)) {
		p_enc->setVertexBuffer(p_buffer, p_offset, p_set_index);
	}
	if (p_shader_set.active_stages.has_flag(RDD::SHADER_STAGE_FRAGMENT_BIT) &&
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_FRAGMENT].update(p_buffer, p_offset, p_set_index)) {
		p_enc->setFragmentBuffer(p_buffer, p_offset, p_set_index);
	}
}

void MDCommandBuffer::_bind_uniforms_argument_buffers(MDUniformSet *p_set, MDShader *p_shader, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(p_shader->uses_argument_buffers);
	DEV_ASSERT(render.encoder.get() != nullptr);

	MTL::RenderCommandEncoder *enc = render.encoder.get();
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		render.resource_tracker.merge_from(p_set->usage_to_resources);
	}

	const UniformSet &shader_set = p_shader->sets[p_set_index];

	// Check if this set has dynamic uniforms.
	if (!shader_set.dynamic_uniforms.is_empty()) {
		// Allocate from the ring buffer.
		uint32_t buffer_size = p_set->arg_buffer_data.size();
		MDRingBuffer::Allocation alloc = allocate_arg_buffer(buffer_size);
		ERR_FAIL_COND(!alloc.is_valid());

		// Copy the base argument buffer data.
		memcpy(alloc.ptr, p_set->arg_buffer_data.ptr(), buffer_size);
		if (shader_set.buffer_sizes.resource_count != 0) {
			// This allocation, not the cached CPU template or a prior frame,
			// owns the size table reached through the copied argument pointer.
			ERR_FAIL_COND(!shader_set.buffer_sizes.write_address(alloc.ptr, alloc.buffer->gpuAddress(), alloc.offset));
			if (sync_mode == RDM::SyncMode::HazardTracking || alloc.buffer->heap() == nullptr) {
				enc->useResource(alloc.buffer, MTL::ResourceUsageRead);
			}
		}

		// Update dynamic buffer GPU addresses.
		uint64_t *ptr = (uint64_t *)alloc.ptr;
		DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
		uint32_t dynamic_index = 0;

		for (uint32_t i : shader_set.dynamic_uniforms) {
			const RDD::BoundUniform &uniform = p_set->uniforms[i];
			const UniformInfo &ui = shader_set.uniforms[i];
			const UniformInfo::Indexes &idx = ui.arg_buffer;

			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xf;

			const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
			uint64_t gpu_address = buf_info->buffer.get()->gpuAddress() + frame_idx * buf_info->size_bytes;
			*(uint64_t *)(ptr + idx.buffer) = gpu_address;
		}

		_set_arg_buffer(enc, shader_set, alloc.buffer, alloc.offset, p_set_index);
		if (p_set_index < RenderState::MAX_CACHED_ARG_SETS) {
			render.bound_arg_buffers[p_set_index] = alloc.buffer;
			render.bound_arg_offsets[p_set_index] = alloc.offset;
		}
		if (p_set_index == render.last_push_binding) {
			render.last_push_binding = UINT32_MAX;
			render.last_push_stages = 0;
		}
	} else {
		MTL::Buffer *arg_buf = p_set->arg_buffer_mtl();
		const uint32_t arg_off = p_set->arg_buffer_offset;
		if (arg_buf != nullptr && shader_set.buffer_sizes.resource_count != 0 &&
				(sync_mode == RDM::SyncMode::HazardTracking ||
						(p_set->arg_arena_bucket == UINT16_MAX ? p_set->arg_buffer.allocation.kind == MetalAllocation::Kind::INVALID : arg_buf->heap() == nullptr))) {
			enc->useResource(arg_buf, MTL::ResourceUsageRead);
		}
		_set_arg_buffer(enc, shader_set, arg_buf, arg_off, p_set_index);
		if (p_set_index < RenderState::MAX_CACHED_ARG_SETS) {
			render.bound_arg_buffers[p_set_index] = arg_buf;
			render.bound_arg_offsets[p_set_index] = arg_off;
		}
		if (p_set_index == render.last_push_binding) {
			render.last_push_binding = UINT32_MAX;
			render.last_push_stages = 0;
		}
	}
}

void MDCommandBuffer::_bind_uniforms_direct(MDUniformSet *p_set, MDShader *p_shader, DirectEncoder p_enc, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(!p_shader->uses_argument_buffers);

	const UniformSet &set = p_shader->sets[p_set_index];
	DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
	uint32_t dynamic_index = 0;

	for (uint32_t i = 0; i < MIN(p_set->uniforms.size(), set.uniforms.size()); i++) {
		const RDD::BoundUniform &uniform = p_set->uniforms[i];
		const UniformInfo &ui = set.uniforms[i];
		const UniformInfo::Indexes &indexes = ui.slot;

		uint32_t frame_idx;
		if (uniform.is_dynamic()) {
			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			frame_idx = (p_dynamic_offsets >> shift) & 0xf;
		} else {
			frame_idx = 0;
		}

		switch (uniform.type) {
			case RDD::UNIFORM_TYPE_SAMPLER: {
				size_t count = uniform.ids.size();
				MTL::SamplerState **objects = ALLOCA_ARRAY(MTL::SamplerState *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<MTL::SamplerState>(uniform.ids[j]);
				}
				NS::Range sampler_range = { indexes.sampler, count };
				p_enc.set(objects, sampler_range);
			} break;
			case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				size_t count = uniform.ids.size() / 2;
				MTL::Texture **textures = ALLOCA_ARRAY(MTL::Texture *, count);
				MTL::SamplerState **samplers = ALLOCA_ARRAY(MTL::SamplerState *, count);
				for (uint32_t j = 0; j < count; j += 1) {
					samplers[j] = rid::get<MTL::SamplerState>(uniform.ids[j * 2 + 0]);
					textures[j] = rid::get<RDM::TextureInfo>(uniform.ids[j * 2 + 1])->texture.get();
				}
				NS::Range sampler_range = { indexes.sampler, count };
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(samplers, sampler_range);
				p_enc.set(textures, texture_range);
			} break;
			case RDD::UNIFORM_TYPE_TEXTURE: {
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);
			} break;
			case RDD::UNIFORM_TYPE_IMAGE: {
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);

				if (indexes.buffer != UINT32_MAX) {
					// Emulated atomic image access.
					MTL::Buffer **bufs = ALLOCA_ARRAY(MTL::Buffer *, count);
					for (size_t j = 0; j < count; j += 1) {
						MTL::Texture *obj = objects[j];
						MTL::Texture *tex = obj->parentTexture() ? obj->parentTexture() : obj;
						bufs[j] = tex->buffer();
					}
					NS::UInteger *offs = ALLOCA_ARRAY(NS::UInteger, count);
					bzero(offs, sizeof(NS::UInteger) * count);
					NS::Range buffer_range = { indexes.buffer, count };
					p_enc.set(bufs, offs, buffer_range);
				}
			} break;
			case RDD::UNIFORM_TYPE_TEXTURE_BUFFER: {
				ERR_PRINT("not implemented: UNIFORM_TYPE_TEXTURE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				ERR_PRINT("not implemented: UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_IMAGE_BUFFER: {
				CRASH_NOW_MSG("not implemented: UNIFORM_TYPE_IMAGE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
				auto *as = (MDAccelerationStructure *)uniform.ids[0].id;
				compute.encoder->setAccelerationStructure(as->resource.get(), indexes.buffer);
			} break;
			case RDD::UNIFORM_TYPE_UNIFORM_BUFFER:
			case RDD::UNIFORM_TYPE_STORAGE_BUFFER: {
				const RDM::BufferInfo *buf_info = (const RDM::BufferInfo *)uniform.ids[0].id;
				p_enc.set(buf_info->buffer.get(), 0, indexes.buffer);
			} break;
			case RDD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
			case RDD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
				p_enc.set(buf_info->buffer.get(), frame_idx * buf_info->size_bytes, indexes.buffer);
			} break;
			case RDD::UNIFORM_TYPE_INPUT_ATTACHMENT: {
				if (p_shader->uses_framebuffer_fetch) {
					break;
				}
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);
			} break;
			default: {
				DEV_ASSERT(false);
			}
		}
	}
}

void MDCommandBuffer::_bind_uniforms_argument_buffers_compute(MDUniformSet *p_set, MDShader *p_shader, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(p_shader->uses_argument_buffers);
	DEV_ASSERT(compute.encoder);

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		compute.resource_tracker.merge_from(p_set->usage_to_resources);
	}

	const UniformSet &shader_set = p_shader->sets[p_set_index];
	if (!shader_set.active_stages.has_flag(RDD::SHADER_STAGE_COMPUTE_BIT)) {
		return;
	}

	// Check if this set has dynamic uniforms.
	if (!shader_set.dynamic_uniforms.is_empty()) {
		// Allocate from the ring buffer.
		uint32_t buffer_size = p_set->arg_buffer_data.size();
		MDRingBuffer::Allocation alloc = allocate_arg_buffer(buffer_size);
		ERR_FAIL_COND(!alloc.is_valid());

		// Copy the base argument buffer data.
		memcpy(alloc.ptr, p_set->arg_buffer_data.ptr(), buffer_size);
		if (shader_set.buffer_sizes.resource_count != 0) {
			ERR_FAIL_COND(!shader_set.buffer_sizes.write_address(alloc.ptr, alloc.buffer->gpuAddress(), alloc.offset));
			if (sync_mode == RDM::SyncMode::HazardTracking || alloc.buffer->heap() == nullptr) {
				enc->useResource(alloc.buffer, MTL::ResourceUsageRead);
			}
		}

		// Update dynamic buffer GPU addresses.
		uint64_t *ptr = (uint64_t *)alloc.ptr;
		DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
		uint32_t dynamic_index = 0;

		for (uint32_t i : shader_set.dynamic_uniforms) {
			const RDD::BoundUniform &uniform = p_set->uniforms[i];
			const UniformInfo &ui = shader_set.uniforms[i];
			const UniformInfo::Indexes &idx = ui.arg_buffer;

			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xf;

			const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
			uint64_t gpu_address = buf_info->buffer.get()->gpuAddress() + frame_idx * buf_info->size_bytes;
			*(uint64_t *)(ptr + idx.buffer) = gpu_address;
		}

		enc->setBuffer(alloc.buffer, alloc.offset, p_set_index);
		if (p_set_index < ComputeState::MAX_CACHED_ARG_SETS) {
			compute.bound_arg_buffers[p_set_index] = alloc.buffer;
			compute.bound_arg_offsets[p_set_index] = alloc.offset;
		}
		if (p_set_index == compute.last_push_binding) {
			compute.last_push_binding = UINT32_MAX;
		}
	} else {
		MTL::Buffer *arg_buf = p_set->arg_buffer_mtl();
		const uint32_t arg_off = p_set->arg_buffer_offset;
		if (arg_buf != nullptr && shader_set.buffer_sizes.resource_count != 0 &&
				(sync_mode == RDM::SyncMode::HazardTracking ||
						(p_set->arg_arena_bucket == UINT16_MAX ? p_set->arg_buffer.allocation.kind == MetalAllocation::Kind::INVALID : arg_buf->heap() == nullptr))) {
			enc->useResource(arg_buf, MTL::ResourceUsageRead);
		}
		if (p_set_index >= ComputeState::MAX_CACHED_ARG_SETS ||
				compute.bound_arg_buffers[p_set_index] != arg_buf ||
				compute.bound_arg_offsets[p_set_index] != arg_off) {
			enc->setBuffer(arg_buf, arg_off, p_set_index);
			if (p_set_index < ComputeState::MAX_CACHED_ARG_SETS) {
				compute.bound_arg_buffers[p_set_index] = arg_buf;
				compute.bound_arg_offsets[p_set_index] = arg_off;
			}
			if (p_set_index == compute.last_push_binding) {
				compute.last_push_binding = UINT32_MAX;
			}
		}
	}
}

GODOT_CLANG_WARNING_POP
