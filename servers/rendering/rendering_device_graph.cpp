/**************************************************************************/
/*  rendering_device_graph.cpp                                            */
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

#include "rendering_device_graph.h"

#define PRINT_RENDER_GRAPH 0
#define FORCE_FULL_ACCESS_BITS 0
#define PRINT_RESOURCE_TRACKER_TOTAL 0
#define PRINT_COMMAND_RECORDING 0

#include <algorithm>
#include <atomic>

static std::atomic<uint64_t> next_record_graph_instance{ 1 };

// Prints the total number of bytes used for draw lists in a frame.
#define PRINT_DRAW_LIST_STATS 0

RenderingDeviceGraph::RenderingDeviceGraph() {
	graph_instance = next_record_graph_instance.fetch_add(1, std::memory_order_relaxed);
	CRASH_COND_MSG(graph_instance == 0, "RenderingDeviceGraph record identity exhausted.");
	driver_honors_barriers = false;
	driver_clears_with_copy_engine = false;
	driver_buffers_require_transitions = false;
	driver_coalesce_compute_passes = false;
	driver_uses_level_fences = false;
	driver_compute_batch_transfers = false;
}

RenderingDeviceGraph::~RenderingDeviceGraph() {
	_cancel_pending_wave_status_commands();
}

void RenderingDeviceGraph::_cancel_pending_wave_status_commands() {
	if (pending_wave_status_commands.is_empty()) {
		return;
	}
	for (uint32_t i = 0; i < pending_wave_status_commands.size(); ++i) {
		const uint32_t cmd_idx = pending_wave_status_commands[i];
		if (cmd_idx >= command_data_offsets.size()) {
			continue;
		}
		const uint32_t off = command_data_offsets[cmd_idx];
		if (off + sizeof(RecordedWaveStatusGatherCommand) > command_data.size()) {
			continue;
		}
		RecordedWaveStatusGatherCommand *cmd = reinterpret_cast<RecordedWaveStatusGatherCommand *>(&command_data[off]);
		if (cmd->type == RecordedCommand::TYPE_WAVE_STATUS_GATHER && cmd->completion_callback != nullptr) {
			RDD::WaveCompletionCallback cb = cmd->completion_callback;
			void *ud = cmd->completion_userdata;
			const uint64_t seq = cmd->wave_exec_seq;
			cmd->completion_callback = nullptr;
			cmd->completion_userdata = nullptr;
			cb(ud, seq, false, false);
		}
	}
	pending_wave_status_commands.clear();
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::capture_command_record(uint32_t p_index) const {
	const RecordHandle handle = { graph_instance, uint64_t(tracking_frame), 1, p_index, 0 };
	return contains_record(handle) ? handle : RecordHandle();
}

bool RenderingDeviceGraph::contains_record(const RecordHandle &p_handle) const {
	if (!p_handle.is_valid() || p_handle.graph_instance != graph_instance || p_handle.graph_frame != uint64_t(tracking_frame)) {
		return false;
	}
	if (p_handle.kind == 5 || p_handle.kind == 6) {
		if (p_handle.index < draw_list_command_indices.size()) {
			const uint32_t cmd_idx = draw_list_command_indices[p_handle.index];
			if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
				const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
				if (command->type == RecordedCommand::TYPE_DRAW_LIST) {
					const auto *list = static_cast<const RecordedDrawListCommand *>(command);
					if (list->list_index == p_handle.index) {
						return p_handle.kind == 5 ? p_handle.offset == 0 : p_handle.offset < list->clear_values_count && p_handle.offset < list->trackers_count && list->load_ops()[p_handle.offset] == RDD::ATTACHMENT_LOAD_OP_CLEAR;
					}
				}
			}
		}
		if (p_handle.index != uint32_t(draw_instruction_list.index) || draw_instruction_list.index <= 0) {
			return false;
		}
		return p_handle.kind == 5 ? p_handle.offset == 0 : p_handle.offset < draw_instruction_list.attachment_operations.size() && p_handle.offset < draw_instruction_list.attachment_clear_values.size() && draw_instruction_list.attachment_operations[p_handle.offset] == ATTACHMENT_OPERATION_CLEAR;
	}
	if (p_handle.kind == 1 || p_handle.kind == 4 || p_handle.kind == 7) {
		if (p_handle.index >= command_count || p_handle.index >= command_data_offsets.size() || command_data_offsets[p_handle.index] >= command_data.size()) {
			return false;
		}
		const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_handle.index]]);
		if (p_handle.kind == 4 || p_handle.kind == 7) {
			return p_handle.offset == 0 && command->type == (p_handle.kind == 4 ? RecordedCommand::TYPE_COMPUTE_LIST : RecordedCommand::TYPE_DRAW_LIST);
		}
		if (command->type == RecordedCommand::TYPE_BUFFER_UPDATE_BATCH || command->type == RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH) {
			return p_handle.offset < static_cast<const RecordedBufferBatchCommand *>(command)->copies_count;
		}
		if (command->type == RecordedCommand::TYPE_BUFFER_CLEAR_BATCH) {
			return p_handle.offset < static_cast<const RecordedBufferClearBatchCommand *>(command)->clears_count;
		}
		if (p_handle.offset != 0) {
			return false;
		}
		return command->type == RecordedCommand::TYPE_BUFFER_UPDATE || command->type == RecordedCommand::TYPE_BUFFER_GET_DATA || command->type == RecordedCommand::TYPE_BUFFER_COPY ||
				command->type == RecordedCommand::TYPE_TEXTURE_CLEAR_COLOR || command->type == RecordedCommand::TYPE_TEXTURE_CLEAR_DEPTH_STENCIL || command->type == RecordedCommand::TYPE_TEXTURE_UPDATE || command->type == RecordedCommand::TYPE_TEXTURE_GET_DATA;
	}
	const uint64_t location = (uint64_t(p_handle.index) << 32) | p_handle.offset;
	if ((p_handle.kind != 2 && p_handle.kind != 3) ||
			(p_handle.kind == 2 && !_has_compute_record_offset(location)) ||
			(p_handle.kind == 3 && !draw_record_offsets.has(location))) {
		return false;
	}
	const uint8_t *data = nullptr;
	uint32_t size = 0;
	if (p_handle.kind == 2 && p_handle.index == uint32_t(compute_instruction_list.index)) {
		data = compute_instruction_list.data.ptr();
		size = compute_instruction_list.data.size();
	} else if (p_handle.kind == 3 && p_handle.index == uint32_t(draw_instruction_list.index)) {
		data = draw_instruction_list.data.ptr();
		size = draw_instruction_list.data.size();
	} else if (p_handle.kind == 2 && p_handle.index < compute_list_command_indices.size()) {
		const uint32_t cmd_idx = compute_list_command_indices[p_handle.index];
		if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
			const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
			if (command->type == RecordedCommand::TYPE_COMPUTE_LIST) {
				const auto *list = static_cast<const RecordedComputeListCommand *>(command);
				if (list->list_index == p_handle.index) {
					data = list->instruction_data();
					size = list->instruction_data_size;
				}
			}
		}
	} else if (p_handle.kind == 3 && p_handle.index < draw_list_command_indices.size()) {
		const uint32_t cmd_idx = draw_list_command_indices[p_handle.index];
		if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
			const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
			if (command->type == RecordedCommand::TYPE_DRAW_LIST) {
				const auto *list = static_cast<const RecordedDrawListCommand *>(command);
				if (list->list_index == p_handle.index) {
					data = list->instruction_data();
					size = list->instruction_data_size;
				}
			}
		}
	}
	if (!data || p_handle.offset > size) {
		return false;
	}
	if (p_handle.kind == 2) {
		if (sizeof(ComputeListInstruction) > size - p_handle.offset) {
			return false;
		}
		const auto *instruction = reinterpret_cast<const ComputeListInstruction *>(data + p_handle.offset);
		return instruction->type == ComputeListInstruction::TYPE_DISPATCH || instruction->type == ComputeListInstruction::TYPE_DISPATCH_INDIRECT;
	}
	if (sizeof(DrawListInstruction) > size - p_handle.offset) {
		return false;
	}
	const auto *instruction = reinterpret_cast<const DrawListInstruction *>(data + p_handle.offset);
	return instruction->type == DrawListInstruction::TYPE_DRAW_INDIRECT || instruction->type == DrawListInstruction::TYPE_DRAW_INDEXED_INDIRECT ||
			instruction->type == DrawListInstruction::TYPE_BIND_UNIFORM_SETS || instruction->type == DrawListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE ||
			instruction->type == DrawListInstruction::TYPE_BIND_PIPELINE || instruction->type == DrawListInstruction::TYPE_DRAW || instruction->type == DrawListInstruction::TYPE_DRAW_INDEXED ||
			instruction->type == DrawListInstruction::TYPE_SET_PUSH_CONSTANT || instruction->type == DrawListInstruction::TYPE_SET_SCISSOR || instruction->type == DrawListInstruction::TYPE_SET_VIEWPORT ||
			instruction->type == DrawListInstruction::TYPE_BIND_VERTEX_BUFFERS || instruction->type == DrawListInstruction::TYPE_BIND_INDEX_BUFFER;
}

bool RenderingDeviceGraph::is_draw_list_closed_by(const RecordHandle &p_begin, const RecordHandle &p_close) const {
	if (p_begin.kind != 5 || p_close.kind != 7 || !contains_record(p_begin) || !contains_record(p_close)) {
		return false;
	}
	const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_close.index]]);
	const auto *list = static_cast<const RecordedDrawListCommand *>(command);
	return list->list_index == p_begin.index;
}

bool RenderingDeviceGraph::is_instruction_in_closed_list(const RecordHandle &p_instruction, const RecordHandle &p_close) const {
	if (p_instruction.kind == 2 && p_close.kind == 4) {
		if (!contains_record(p_instruction) || !contains_record(p_close)) {
			return false;
		}
		const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_close.index]]);
		const auto *list = static_cast<const RecordedComputeListCommand *>(command);
		return list->list_index == p_instruction.index && p_instruction.offset <= list->instruction_data_size &&
				sizeof(ComputeListInstruction) <= list->instruction_data_size - p_instruction.offset;
	}
	if (p_instruction.kind != 3 || p_close.kind != 7 || !contains_record(p_instruction) || !contains_record(p_close)) {
		return false;
	}
	const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_close.index]]);
	const auto *list = static_cast<const RecordedDrawListCommand *>(command);
	return list->list_index == p_instruction.index && p_instruction.offset <= list->instruction_data_size &&
			sizeof(DrawListInstruction) <= list->instruction_data_size - p_instruction.offset;
}

bool RenderingDeviceGraph::is_draw_in_closed_list(const RecordHandle &p_draw, const RecordHandle &p_close) const {
	if (p_draw.kind != 3 || p_close.kind != 7 || !contains_record(p_draw) || !contains_record(p_close)) {
		return false;
	}
	const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_close.index]]);
	const auto *list = static_cast<const RecordedDrawListCommand *>(command);
	if (list->list_index != p_draw.index || p_draw.offset > list->instruction_data_size || sizeof(DrawListInstruction) > list->instruction_data_size - p_draw.offset) {
		return false;
	}
	const auto *instruction = reinterpret_cast<const DrawListInstruction *>(list->instruction_data() + p_draw.offset);
	return instruction->type == DrawListInstruction::TYPE_DRAW || instruction->type == DrawListInstruction::TYPE_DRAW_INDEXED ||
			instruction->type == DrawListInstruction::TYPE_DRAW_INDIRECT || instruction->type == DrawListInstruction::TYPE_DRAW_INDEXED_INDIRECT;
}

bool RenderingDeviceGraph::_resolve_record_command_index(const RecordHandle &p_handle, uint32_t &r_index) const {
	if (!contains_record(p_handle)) {
		return false;
	}
	if (p_handle.kind == 1 || p_handle.kind == 4 || p_handle.kind == 7) {
		r_index = p_handle.index;
		return true;
	}
	if (p_handle.kind == 2) {
		if (p_handle.index < compute_list_command_indices.size()) {
			const uint32_t cmd_idx = compute_list_command_indices[p_handle.index];
			if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
				const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
				if (command->type == RecordedCommand::TYPE_COMPUTE_LIST && static_cast<const RecordedComputeListCommand *>(command)->list_index == p_handle.index) {
					r_index = cmd_idx;
					return true;
				}
			}
		}
		return false;
	}
	if (p_handle.kind == 3 || p_handle.kind == 5 || p_handle.kind == 6) {
		if (p_handle.index < draw_list_command_indices.size()) {
			const uint32_t cmd_idx = draw_list_command_indices[p_handle.index];
			if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
				const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
				if (command->type == RecordedCommand::TYPE_DRAW_LIST && static_cast<const RecordedDrawListCommand *>(command)->list_index == p_handle.index) {
					r_index = cmd_idx;
					return true;
				}
			}
		}
		return false;
	}
	return false;
}

bool RenderingDeviceGraph::_resolve_single_dispatch_command(const RecordHandle &p_handle, uint32_t &r_index) const {
	if ((p_handle.kind != 2 && p_handle.kind != 4) || !_resolve_record_command_index(p_handle, r_index)) {
		return false;
	}
	const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[r_index]]);
	if (command->type != RecordedCommand::TYPE_COMPUTE_LIST) {
		return false;
	}
	const auto *list = static_cast<const RecordedComputeListCommand *>(command);
	uint32_t dispatches = 0;
	for (uint64_t location : compute_record_offsets) {
		if (uint32_t(location >> 32) == list->list_index && ++dispatches > 1) {
			return false;
		}
	}
	return dispatches == 1;
}

bool RenderingDeviceGraph::is_latest_buffer_writer(const ResourceTracker *p_tracker, const RecordHandle &p_producer) const {
	if (!driver || graph_end_called || driver_buffers_require_transitions || has_driver_callbacks() || !p_tracker ||
			!p_tracker->buffer_driver_id.id || p_tracker->texture_driver_id.id || p_tracker->acceleration_structure_driver_id.id ||
			p_tracker->parent || p_tracker->command_frame != tracking_frame || p_tracker->write_command_list_enabled ||
			p_tracker->draw_list_index >= 0 || p_tracker->raytracing_list_index >= 0) {
		return false;
	}
	uint32_t producer;
	if (!_resolve_single_dispatch_command(p_producer, producer) || p_tracker->write_command_or_list_index != int32_t(producer)) {
		return false;
	}
	// add_compute_list_usage changes compute_list_index before list closure;
	// the old writer field alone must not certify an open later source use.
	if (p_tracker->compute_list_index < 0) {
		return false;
	}
	const uint32_t list_idx = uint32_t(p_tracker->compute_list_index);
	if (list_idx < compute_list_command_indices.size()) {
		const uint32_t cmd_idx = compute_list_command_indices[list_idx];
		if (cmd_idx < command_count && cmd_idx < command_data_offsets.size() && command_data_offsets[cmd_idx] < command_data.size()) {
			const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
			return command->type == RecordedCommand::TYPE_COMPUTE_LIST &&
					static_cast<const RecordedComputeListCommand *>(command)->list_index == list_idx;
		}
	}
	return false;
}

bool RenderingDeviceGraph::has_buffer_read_dependency(const ResourceTracker *p_tracker, const RecordHandle &p_producer, const RecordHandle &p_reader) const {
	if (!is_latest_buffer_writer(p_tracker, p_producer) || p_tracker->usage != RESOURCE_USAGE_STORAGE_BUFFER_READ ||
			p_tracker->compute_list_usage != RESOURCE_USAGE_STORAGE_BUFFER_READ) {
		return false;
	}
	uint32_t producer, reader;
	if (!_resolve_single_dispatch_command(p_producer, producer) || !_resolve_single_dispatch_command(p_reader, reader) ||
			producer >= reader || p_tracker->command_index != int32_t(reader)) {
		return false;
	}
	bool actual_read = false;
	uint32_t visited = 0;
	for (int32_t node = p_tracker->read_full_command_list_index; node >= 0;) {
		if (uint32_t(node) >= command_list_nodes.size() || visited++ >= command_list_nodes.size()) {
			return false;
		}
		const auto &entry = command_list_nodes[node];
		actual_read |= entry.command_index == int32_t(reader);
		node = entry.next_list_index;
	}
	if (!actual_read) {
		return false;
	}
	const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[producer]]);
	visited = 0;
	for (int32_t node = command->adjacent_command_list_index; node >= 0;) {
		if (uint32_t(node) >= command_list_nodes.size() || visited++ >= command_list_nodes.size()) {
			return false;
		}
		const auto &entry = command_list_nodes[node];
		if (entry.command_index == int32_t(reader)) {
			return true;
		}
		node = entry.next_list_index;
	}
	return false;
}

bool RenderingDeviceGraph::has_driver_callbacks() const {
	for (uint32_t i = 0; i < command_count; ++i) {
		const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[i]]);
		if (command->type == RecordedCommand::TYPE_DRIVER_CALLBACK) {
			return true;
		}
	}
	return false;
}

bool RenderingDeviceGraph::has_synchronization_edge(const RecordHandle &p_before, const RecordHandle &p_after) const {
	uint32_t source;
	uint32_t destination;
	if (!_resolve_record_command_index(p_before, source) || !_resolve_record_command_index(p_after, destination) || source >= destination) {
		return false;
	}
	const auto *next = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[destination]]);
	if (next->consumed_synchronization_begin < 0 || source < uint32_t(next->consumed_synchronization_begin)) {
		return false;
	}
	const auto *previous = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[source]]);
	for (int32_t node = previous->adjacent_command_list_index; node >= 0; node = command_list_nodes[node].next_list_index) {
		if (uint32_t(node) >= command_list_nodes.size()) {
			return false;
		}
		if (command_list_nodes[node].command_index == int32_t(destination)) {
			return true;
		}
	}
	return false;
}

RenderingDeviceGraph::DependencyPathResult RenderingDeviceGraph::query_dependency_path(const RecordHandle &p_before, const RecordHandle &p_after, const DependencyPathScratch &p_scratch, uint32_t &r_path_length) const {
	r_path_length = 0;
	uint32_t source;
	uint32_t destination;
	if (!_resolve_record_command_index(p_before, source) || !_resolve_record_command_index(p_after, destination)) {
		return DependencyPathResult::Invalid;
	}
	if (source >= destination) {
		return DependencyPathResult::NotFound;
	}
	return _query_dependency_path(source, destination, p_scratch, r_path_length);
}

RenderingDeviceGraph::DependencyPathResult RenderingDeviceGraph::_query_dependency_path(uint32_t p_source, uint32_t p_destination, const DependencyPathScratch &p_scratch, uint32_t &r_path_length) const {
	r_path_length = 0;
	if (p_scratch.capacity < command_count) {
		return DependencyPathResult::InsufficientScratch;
	}
	const uintptr_t distances_address = reinterpret_cast<uintptr_t>(p_scratch.distances);
	const uintptr_t pending_address = reinterpret_cast<uintptr_t>(p_scratch.pending);
	const uint64_t bytes = uint64_t(command_count) * sizeof(uint32_t);
	const uintptr_t length_address = reinterpret_cast<uintptr_t>(&r_path_length);
	if (!p_scratch.distances || !p_scratch.pending || distances_address % alignof(uint32_t) != 0 || pending_address % alignof(uint32_t) != 0 ||
			bytes > UINTPTR_MAX - distances_address || bytes > UINTPTR_MAX - pending_address ||
			(distances_address < pending_address + bytes && pending_address < distances_address + bytes) ||
			(length_address >= distances_address && length_address < distances_address + bytes) ||
			(length_address >= pending_address && length_address < pending_address + bytes)) {
		return DependencyPathResult::Invalid;
	}
	if (p_source >= command_count || p_destination >= command_count || command_count > command_data_offsets.size()) {
		return DependencyPathResult::Invalid;
	}
	for (uint32_t i = 0; i < command_count; i++) {
		p_scratch.distances[i] = UINT32_MAX;
	}
	uint32_t pending_count = 1;
	p_scratch.distances[p_source] = 0;
	p_scratch.pending[0] = p_source;
	for (uint32_t pending_index = 0; pending_index < pending_count; pending_index++) {
		const uint32_t current = p_scratch.pending[pending_index];
		if (current >= command_count || command_data_offsets[current] > command_data.size() ||
				sizeof(RecordedCommand) > command_data.size() - command_data_offsets[current]) {
			return DependencyPathResult::Invalid;
		}
		const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[current]]);
		uint32_t visited_edges = 0;
		for (int32_t node = command->adjacent_command_list_index; node >= 0;) {
			if (uint32_t(node) >= command_list_nodes.size() || visited_edges++ >= command_list_nodes.size()) {
				return DependencyPathResult::Invalid;
			}
			const RecordedCommandListNode &edge = command_list_nodes[node];
			if (edge.command_index < 0 || uint32_t(edge.command_index) >= command_count || uint32_t(edge.command_index) <= current) {
				return DependencyPathResult::Invalid;
			}
			const uint32_t next = uint32_t(edge.command_index);
			const uint32_t next_distance = p_scratch.distances[current] + 1;
			if (next == p_destination) {
				r_path_length = next_distance;
				return DependencyPathResult::Found;
			}
			if (p_scratch.distances[next] == UINT32_MAX) {
				if (pending_count >= command_count) {
					return DependencyPathResult::Invalid;
				}
				p_scratch.distances[next] = next_distance;
				p_scratch.pending[pending_count++] = next;
			}
			node = edge.next_list_index;
		}
	}
	return DependencyPathResult::NotFound;
}

bool RenderingDeviceGraph::has_dependency_path(const RecordHandle &p_before, const RecordHandle &p_after, uint32_t &r_path_length) const {
	r_path_length = 0;
	uint32_t source;
	uint32_t destination;
	if (!_resolve_record_command_index(p_before, source) || !_resolve_record_command_index(p_after, destination) || source >= destination) {
		return false;
	}
	LocalVector<uint32_t> distances;
	LocalVector<uint32_t> pending;
	distances.resize(command_count);
	pending.resize(command_count);
	return _query_dependency_path(source, destination, { distances.ptr(), pending.ptr(), command_count }, r_path_length) == DependencyPathResult::Found;
}

RenderingDeviceGraph::RecordMappingState RenderingDeviceGraph::record_mapping_state(const RecordHandle &p_handle) const {
	if (!contains_record(p_handle)) {
		return RecordMappingState::Invalid;
	}
	uint32_t slot;
	if (resolve_record_command_buffer_slot(p_handle, slot)) {
		return RecordMappingState::Recorded;
	}
	if (!graph_end_called) {
		return RecordMappingState::Pending;
	}
	return command_buffer_begin_failed ? RecordMappingState::Failed : RecordMappingState::Unknown;
}

bool RenderingDeviceGraph::_has_compute_record_offset(uint64_t p_location) const {
	const uint32_t n = compute_record_offsets.size();
	if (n == 0) {
		return false;
	}
	const uint64_t *ptr = compute_record_offsets.ptr();
	if (likely(compute_record_offsets_sorted)) {
		return std::binary_search(ptr, ptr + n, p_location);
	}
	for (uint32_t i = 0; i < n; ++i) {
		if (ptr[i] == p_location) {
			return true;
		}
	}
	return false;
}

bool RenderingDeviceGraph::resolve_record_command_buffer_slot(const RecordHandle &p_handle, uint32_t &r_slot) const {
	uint32_t command_index;
	if (!_resolve_record_command_index(p_handle, command_index)) {
		return false;
	}
	if (command_index >= command_buffer_slots.size() || command_buffer_slots[command_index] == UINT32_MAX ||
			command_buffer_slots[command_index] >= command_buffer_begun.size() || !command_buffer_begun[command_buffer_slots[command_index]]) {
		return false;
	}
	r_slot = command_buffer_slots[command_index];
	return true;
}

bool RenderingDeviceGraph::resolve_record_command_buffer_slot_batch(const RecordHandle &p_handle, uint32_t &r_slot, uint32_t &r_cached_kind, uint32_t &r_cached_index, uint32_t &r_cached_slot, uint32_t &r_cached_limit, uint32_t &r_cached_compute_cursor) const {
	if (likely(p_handle.is_valid() && p_handle.graph_instance == graph_instance && p_handle.graph_frame == uint64_t(tracking_frame))) {
		if (p_handle.kind == 1 && r_cached_kind == 1 && p_handle.index == r_cached_index && p_handle.offset < r_cached_limit) {
			r_slot = r_cached_slot;
			return true;
		}
		if (p_handle.kind == 2 && r_cached_kind == 2 && p_handle.index == r_cached_index && compute_record_offsets_sorted) {
			const uint64_t loc = (uint64_t(p_handle.index) << 32) | p_handle.offset;
			const uint32_t n = compute_record_offsets.size();
			const uint64_t *ptr = compute_record_offsets.ptr();
			uint32_t cur = r_cached_compute_cursor;
			if (likely(cur < n && ptr[cur] == loc)) {
				r_cached_compute_cursor = cur + 1u;
				r_slot = r_cached_slot;
				return true;
			}
			while (cur < n && ptr[cur] < loc) {
				++cur;
			}
			if (cur < n && ptr[cur] == loc) {
				r_cached_compute_cursor = cur + 1u;
				r_slot = r_cached_slot;
				return true;
			}
		}
	}
	if (!resolve_record_command_buffer_slot(p_handle, r_slot)) {
		return false;
	}
	if (p_handle.kind == 1 && p_handle.index < command_count && p_handle.index < command_data_offsets.size()) {
		const auto *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_handle.index]]);
		if (command->type == RecordedCommand::TYPE_BUFFER_UPDATE_BATCH || command->type == RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH) {
			r_cached_kind = 1;
			r_cached_index = p_handle.index;
			r_cached_slot = r_slot;
			r_cached_limit = static_cast<const RecordedBufferBatchCommand *>(command)->copies_count;
		} else if (command->type == RecordedCommand::TYPE_BUFFER_CLEAR_BATCH) {
			r_cached_kind = 1;
			r_cached_index = p_handle.index;
			r_cached_slot = r_slot;
			r_cached_limit = static_cast<const RecordedBufferClearBatchCommand *>(command)->clears_count;
		}
	} else if (p_handle.kind == 2 && compute_record_offsets_sorted) {
		r_cached_kind = 2;
		r_cached_index = p_handle.index;
		r_cached_slot = r_slot;
		r_cached_limit = 0;
		const uint64_t loc = (uint64_t(p_handle.index) << 32) | p_handle.offset;
		const uint64_t *ptr = compute_record_offsets.ptr();
		const uint32_t n = compute_record_offsets.size();
		const uint64_t *it = std::lower_bound(ptr, ptr + n, loc);
		r_cached_compute_cursor = (it < ptr + n && *it == loc) ? uint32_t((it - ptr) + 1) : 0u;
	}
	return true;
}

bool RenderingDeviceGraph::resolve_record_command_buffer(const RecordHandle &p_handle, RDD::CommandBufferID &r_command_buffer) const {
	uint32_t slot;
	if (!resolve_record_command_buffer_slot(p_handle, slot)) {
		return false;
	}
	if (slot >= command_buffer_ids.size() || slot >= command_buffer_begun.size() || !command_buffer_ids[slot] || !command_buffer_begun[slot]) {
		return false;
	}
	r_command_buffer = command_buffer_ids[slot];
	return true;
}

String RenderingDeviceGraph::_usage_to_string(ResourceUsage p_usage) {
	switch (p_usage) {
		case RESOURCE_USAGE_NONE:
			return "None";
		case RESOURCE_USAGE_COPY_FROM:
			return "Copy From";
		case RESOURCE_USAGE_COPY_TO:
			return "Copy To";
		case RESOURCE_USAGE_RESOLVE_FROM:
			return "Resolve From";
		case RESOURCE_USAGE_RESOLVE_TO:
			return "Resolve To";
		case RESOURCE_USAGE_UNIFORM_BUFFER_READ:
			return "Uniform Buffer Read";
		case RESOURCE_USAGE_INDIRECT_BUFFER_READ:
			return "Indirect Buffer Read";
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ:
			return "Indirect and Storage Buffer Read";
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE:
			return "Indirect Read and Storage Buffer Read Write";
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ:
			return "Texture Buffer Read";
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ_WRITE:
			return "Texture Buffer Read Write";
		case RESOURCE_USAGE_STORAGE_BUFFER_READ:
			return "Storage Buffer Read";
		case RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE:
			return "Storage Buffer Read Write";
		case RESOURCE_USAGE_VERTEX_BUFFER_READ:
			return "Vertex Buffer Read";
		case RESOURCE_USAGE_INDEX_BUFFER_READ:
			return "Index Buffer Read";
		case RESOURCE_USAGE_TEXTURE_SAMPLE:
			return "Texture Sample";
		case RESOURCE_USAGE_STORAGE_IMAGE_READ:
			return "Storage Image Read";
		case RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE:
			return "Storage Image Read Write";
		case RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE:
			return "Attachment Color Read Write";
		case RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE:
			return "Attachment Depth Stencil Read Write";
		case RESOURCE_USAGE_GENERAL:
			return "General";
		default:
			ERR_FAIL_V_MSG("Invalid", vformat("Invalid resource usage %d.", p_usage));
	}
}

// An indirect argument buffer may also hold shader-visible counters or draw data.
void RenderingDeviceGraph::_merge_list_usage(ResourceUsage &r_usage, ResourceUsage p_usage) {
	if (r_usage == p_usage) {
		return;
	}
	if ((r_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ && p_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE) ||
			(r_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE && p_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ)) {
		r_usage = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
		return;
	}
	auto is_indirect = [](ResourceUsage p) {
		return p == RESOURCE_USAGE_INDIRECT_BUFFER_READ || p == RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ || p == RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE;
	};
	auto is_storage = [](ResourceUsage p) {
		return p == RESOURCE_USAGE_STORAGE_BUFFER_READ || p == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE || p == RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ || p == RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE;
	};
	if ((is_indirect(r_usage) && is_storage(p_usage)) || (is_storage(r_usage) && is_indirect(p_usage))) {
		r_usage = (_is_write_usage(r_usage) || _is_write_usage(p_usage)) ? RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE : RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ;
		return;
	}
#ifdef DEV_ENABLED
	ERR_FAIL_MSG(vformat("Incompatible resource usages in one command list: %s and %s.", _usage_to_string(r_usage), _usage_to_string(p_usage)));
#endif
}

bool RenderingDeviceGraph::_is_write_usage(ResourceUsage p_usage) {
	switch (p_usage) {
		case RESOURCE_USAGE_COPY_FROM:
		case RESOURCE_USAGE_RESOLVE_FROM:
		case RESOURCE_USAGE_UNIFORM_BUFFER_READ:
		case RESOURCE_USAGE_INDIRECT_BUFFER_READ:
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ:
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ:
		case RESOURCE_USAGE_STORAGE_BUFFER_READ:
		case RESOURCE_USAGE_VERTEX_BUFFER_READ:
		case RESOURCE_USAGE_INDEX_BUFFER_READ:
		case RESOURCE_USAGE_TEXTURE_SAMPLE:
		case RESOURCE_USAGE_STORAGE_IMAGE_READ:
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_SHADING_RATE_READ:
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_DENSITY_MAP_READ:
		case RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ:
			return false;
		case RESOURCE_USAGE_COPY_TO:
		case RESOURCE_USAGE_RESOLVE_TO:
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ_WRITE:
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE:
		case RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE:
		case RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE:
		case RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE:
		case RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE:
		case RESOURCE_USAGE_GENERAL:
		case RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ_WRITE:
			return true;
		default:
			DEV_ASSERT(false && "Invalid resource tracker usage.");
			return false;
	}
}

RDD::TextureLayout RenderingDeviceGraph::_usage_to_image_layout(ResourceUsage p_usage) {
	switch (p_usage) {
		case RESOURCE_USAGE_COPY_FROM:
			return RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL;
		case RESOURCE_USAGE_COPY_TO:
			return RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL;
		case RESOURCE_USAGE_RESOLVE_FROM:
			return RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL;
		case RESOURCE_USAGE_RESOLVE_TO:
			return RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL;
		case RESOURCE_USAGE_TEXTURE_SAMPLE:
			return RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		case RESOURCE_USAGE_STORAGE_IMAGE_READ:
		case RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE:
			return RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL;
		case RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE:
			return RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		case RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE:
			return RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_SHADING_RATE_READ:
			return RDD::TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL;
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_DENSITY_MAP_READ:
			return RDD::TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL;
		case RESOURCE_USAGE_GENERAL:
			return RDD::TEXTURE_LAYOUT_GENERAL;
		case RESOURCE_USAGE_NONE:
			return RDD::TEXTURE_LAYOUT_UNDEFINED;
		default:
			DEV_ASSERT(false && "Invalid resource tracker usage or not an image usage.");
			return RDD::TEXTURE_LAYOUT_UNDEFINED;
	}
}

RDD::BarrierAccessBits RenderingDeviceGraph::_usage_to_access_bits(ResourceUsage p_usage) {
#if FORCE_FULL_ACCESS_BITS
	return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT);
#else
	switch (p_usage) {
		case RESOURCE_USAGE_NONE:
			return RDD::BarrierAccessBits(0);
		case RESOURCE_USAGE_COPY_FROM:
			return RDD::BARRIER_ACCESS_COPY_READ_BIT;
		case RESOURCE_USAGE_COPY_TO:
			return RDD::BARRIER_ACCESS_COPY_WRITE_BIT;
		case RESOURCE_USAGE_RESOLVE_FROM:
			return RDD::BARRIER_ACCESS_RESOLVE_READ_BIT;
		case RESOURCE_USAGE_RESOLVE_TO:
			return RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT;
		case RESOURCE_USAGE_UNIFORM_BUFFER_READ:
			return RDD::BARRIER_ACCESS_UNIFORM_READ_BIT;
		case RESOURCE_USAGE_INDIRECT_BUFFER_READ:
			return RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT;
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT | RDD::BARRIER_ACCESS_SHADER_READ_BIT);
		case RESOURCE_USAGE_INDIRECT_STORAGE_BUFFER_READ_WRITE:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT | RDD::BARRIER_ACCESS_SHADER_READ_BIT | RDD::BARRIER_ACCESS_SHADER_WRITE_BIT);
		case RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ:
			return RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT;
		case RESOURCE_USAGE_STORAGE_BUFFER_READ:
		case RESOURCE_USAGE_STORAGE_IMAGE_READ:
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ:
		case RESOURCE_USAGE_TEXTURE_SAMPLE:
			return RDD::BARRIER_ACCESS_SHADER_READ_BIT;
		case RESOURCE_USAGE_TEXTURE_BUFFER_READ_WRITE:
		case RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE:
		case RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_SHADER_READ_BIT | RDD::BARRIER_ACCESS_SHADER_WRITE_BIT);
		case RESOURCE_USAGE_VERTEX_BUFFER_READ:
			return RDD::BARRIER_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
		case RESOURCE_USAGE_INDEX_BUFFER_READ:
			return RDD::BARRIER_ACCESS_INDEX_READ_BIT;
		case RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_READ_BIT | RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
		case RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_SHADING_RATE_READ:
			return RDD::BARRIER_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT;
		case RESOURCE_USAGE_ATTACHMENT_FRAGMENT_DENSITY_MAP_READ:
			return RDD::BARRIER_ACCESS_FRAGMENT_DENSITY_MAP_ATTACHMENT_READ_BIT;
		case RESOURCE_USAGE_GENERAL:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT);
		case RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ_WRITE:
			return RDD::BarrierAccessBits(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT | RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT);
		default:
			DEV_ASSERT(false && "Invalid usage.");
			return RDD::BarrierAccessBits(0);
	}
#endif
}

bool RenderingDeviceGraph::_check_command_intersection(ResourceTracker *p_resource_tracker, int32_t p_previous_command_index, int32_t p_command_index) const {
	if (p_resource_tracker->usage != RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE && p_resource_tracker->usage != RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE) {
		// We don't check possible intersections for usages that aren't consecutive color or depth writes.
		return true;
	}

	const uint32_t previous_command_data_offset = command_data_offsets[p_previous_command_index];
	const uint32_t current_command_data_offset = command_data_offsets[p_command_index];
	const RecordedDrawListCommand &previous_draw_list_command = *reinterpret_cast<const RecordedDrawListCommand *>(&command_data[previous_command_data_offset]);
	const RecordedDrawListCommand &current_draw_list_command = *reinterpret_cast<const RecordedDrawListCommand *>(&command_data[current_command_data_offset]);
	if (previous_draw_list_command.type != RecordedCommand::TYPE_DRAW_LIST || current_draw_list_command.type != RecordedCommand::TYPE_DRAW_LIST) {
		// We don't check possible intersections if both commands aren't draw lists.
		return true;
	}

	// We check if the region used by both draw lists have an intersection.
	return previous_draw_list_command.region.intersects(current_draw_list_command.region);
}

bool RenderingDeviceGraph::_check_command_partial_coverage(ResourceTracker *p_resource_tracker, int32_t p_command_index) const {
	if (p_resource_tracker->usage != RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE && p_resource_tracker->usage != RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE) {
		// We don't check for partial coverage in usages that aren't attachment writes.
		return false;
	}

	const uint32_t command_data_offset = command_data_offsets[p_command_index];
	const RecordedDrawListCommand &draw_list_command = *reinterpret_cast<const RecordedDrawListCommand *>(&command_data[command_data_offset]);
	if (draw_list_command.type != RecordedCommand::TYPE_DRAW_LIST) {
		// We don't check for partial coverage on commands that aren't draw lists.
		return false;
	}

	Rect2i texture_region(Point2i(0, 0), p_resource_tracker->texture_size);
	return !draw_list_command.region.encloses(texture_region);
}

int32_t RenderingDeviceGraph::_add_to_command_list(int32_t p_command_index, int32_t p_list_index) {
	DEV_ASSERT(p_command_index < int32_t(command_count));
	DEV_ASSERT(p_list_index < int32_t(command_list_nodes.size()));

	int32_t next_index = int32_t(command_list_nodes.size());
	command_list_nodes.resize(next_index + 1);

	RecordedCommandListNode &new_node = command_list_nodes[next_index];
	new_node.command_index = p_command_index;
	new_node.next_list_index = p_list_index;
	return next_index;
}

void RenderingDeviceGraph::_add_adjacent_command(int32_t p_previous_command_index, int32_t p_command_index, RecordedCommand *r_command) {
	const uint32_t previous_command_data_offset = command_data_offsets[p_previous_command_index];
	RecordedCommand &previous_command = *reinterpret_cast<RecordedCommand *>(&command_data[previous_command_data_offset]);
	if (previous_command.last_adjacent_command_index != p_command_index) {
		previous_command.last_adjacent_command_index = p_command_index;
		previous_command.adjacent_command_list_index = _add_to_command_list(p_command_index, previous_command.adjacent_command_list_index);
	}
	previous_command.next_stages = previous_command.next_stages | r_command->self_stages;
	r_command->previous_stages = r_command->previous_stages | previous_command.self_stages;
}

int32_t RenderingDeviceGraph::_add_to_slice_read_list(int32_t p_command_index, Rect2i p_subresources, int32_t p_list_index) {
	DEV_ASSERT(p_command_index < int32_t(command_count));
	DEV_ASSERT(p_list_index < int32_t(read_slice_list_nodes.size()));

	int32_t next_index = int32_t(read_slice_list_nodes.size());
	read_slice_list_nodes.resize(next_index + 1);

	RecordedSliceListNode &new_node = read_slice_list_nodes[next_index];
	new_node.command_index = p_command_index;
	new_node.next_list_index = p_list_index;
	new_node.subresources = p_subresources;
	return next_index;
}

int32_t RenderingDeviceGraph::_add_to_write_list(int32_t p_command_index, Rect2i p_subresources, int32_t p_list_index, bool p_partial_coverage) {
	DEV_ASSERT(p_command_index < int32_t(command_count));
	DEV_ASSERT(p_list_index < int32_t(write_slice_list_nodes.size()));

	int32_t next_index = int32_t(write_slice_list_nodes.size());
	write_slice_list_nodes.resize(next_index + 1);

	RecordedSliceListNode &new_node = write_slice_list_nodes[next_index];
	new_node.command_index = p_command_index;
	new_node.next_list_index = p_list_index;
	new_node.subresources = p_subresources;
	new_node.partial_coverage = p_partial_coverage;
	return next_index;
}

// Ensures all commands are 8-byte aligned.
#define GRAPH_ALIGN(x) (((x) + 7u) & 0xFFFFFFF8u)

RenderingDeviceGraph::RecordedCommand *RenderingDeviceGraph::_allocate_command(uint32_t p_command_size, int32_t &r_command_index) {
	uint32_t command_data_offset = command_data.size();
	command_data_offset = GRAPH_ALIGN(command_data_offset);
	command_data_offsets.push_back(command_data_offset);
	command_buffer_slots.push_back(UINT32_MAX);
	command_data.resize_uninitialized(command_data_offset + p_command_size);
	r_command_index = command_count++;
	RecordedCommand *new_command = reinterpret_cast<RecordedCommand *>(&command_data[command_data_offset]);
	*new_command = RecordedCommand();
	return new_command;
}

RenderingDeviceGraph::DrawListInstruction *RenderingDeviceGraph::_allocate_draw_list_instruction(uint32_t p_instruction_size) {
	uint32_t draw_list_data_offset = draw_instruction_list.data.size();
	draw_list_data_offset = GRAPH_ALIGN(draw_list_data_offset);
	draw_instruction_list.data.resize_uninitialized(draw_list_data_offset + p_instruction_size);
	return reinterpret_cast<DrawListInstruction *>(&draw_instruction_list.data[draw_list_data_offset]);
}

RenderingDeviceGraph::ComputeListInstruction *RenderingDeviceGraph::_allocate_compute_list_instruction(uint32_t p_instruction_size) {
	uint32_t compute_list_data_offset = compute_instruction_list.data.size();
	compute_list_data_offset = GRAPH_ALIGN(compute_list_data_offset);
	compute_instruction_list.data.resize_uninitialized(compute_list_data_offset + p_instruction_size);
	return reinterpret_cast<ComputeListInstruction *>(&compute_instruction_list.data[compute_list_data_offset]);
}

void RenderingDeviceGraph::_check_discardable_attachment_dependency(ResourceTracker *p_resource_tracker, int32_t p_previous_command_index, int32_t p_command_index) {
	if (!p_resource_tracker->is_discardable) {
		return;
	}

	bool needs_depth_or_color_store = true;
	bool needs_stencil_store = false;

	// Determine whether the dependent command needs color/depth and/or stencil contents from the previous draw pass.
	uint32_t command_offset = command_data_offsets[p_command_index];
	RecordedCommand *next_command = reinterpret_cast<RecordedCommand *>(&command_data[command_offset]);
	if (next_command->type == RecordedCommand::TYPE_DRAW_LIST) {
		RecordedDrawListCommand *draw_list_command = static_cast<RecordedDrawListCommand *>(next_command);
		ResourceTracker **trackers = draw_list_command->trackers();
		bool found_as_attachment = false;
		for (uint32_t i = 0; i < draw_list_command->trackers_count; i++) {
			if (trackers[i] == p_resource_tracker) {
				found_as_attachment = true;
				if (draw_list_command->load_ops()[i] == RDD::ATTACHMENT_LOAD_OP_CLEAR || draw_list_command->load_ops()[i] == RDD::ATTACHMENT_LOAD_OP_DONT_CARE) {
					needs_depth_or_color_store = false;
				}
				if (draw_list_command->stencil_load_ops()[i] == RDD::ATTACHMENT_LOAD_OP_LOAD) {
					needs_stencil_store = true;
				}
				break;
			} else if (trackers[i] != nullptr && trackers[i]->parent == p_resource_tracker) {
				found_as_attachment = true;
				if (draw_list_command->stencil_load_ops()[i] == RDD::ATTACHMENT_LOAD_OP_LOAD) {
					needs_stencil_store = true;
				}
			}
		}
		if (!found_as_attachment) {
			needs_depth_or_color_store = true;
			needs_stencil_store = false;
		}
	} else if (next_command->type == RecordedCommand::TYPE_TEXTURE_COPY ||
			next_command->type == RecordedCommand::TYPE_TEXTURE_GET_DATA ||
			next_command->type == RecordedCommand::TYPE_TEXTURE_RESOLVE) {
		needs_depth_or_color_store = true;
		needs_stencil_store = true;
	} else {
		// Compute/raytracing/shader sampling only reads color or depth aspect, never stencil.
		needs_depth_or_color_store = true;
		needs_stencil_store = false;
	}

	if (!needs_depth_or_color_store && !needs_stencil_store) {
		return;
	}

	_store_attachment(p_resource_tracker, p_previous_command_index, needs_depth_or_color_store, needs_stencil_store);
}

// Next-frame samples cannot create graph dependencies. Preserve depth from the
// last draw (or partial draws) without forcing a stencil store or changing loads.
void RenderingDeviceGraph::preserve_depth_attachment(ResourceTracker *p_tracker) {
	if (!p_tracker->is_discardable || p_tracker->command_frame != tracking_frame || p_tracker->write_command_or_list_index < 0) {
		return;
	}
	if (p_tracker->write_command_list_enabled) {
		for (int32_t i = p_tracker->write_command_or_list_index; i >= 0; i = write_slice_list_nodes[i].next_list_index) {
			_store_attachment(p_tracker, write_slice_list_nodes[i].command_index, true, false);
		}
	} else {
		_store_attachment(p_tracker, p_tracker->write_command_or_list_index, true, false);
	}
}

void RenderingDeviceGraph::_store_attachment(ResourceTracker *p_resource_tracker, int32_t p_command_index, bool p_store_color_or_depth, bool p_store_stencil) {
	// Check if the previous command is a draw list.
	uint32_t previous_command_offset = command_data_offsets[p_command_index];
	RecordedDrawListCommand *previous_draw_list_command = reinterpret_cast<RecordedDrawListCommand *>(&command_data[previous_command_offset]);
	if (previous_draw_list_command->type != RecordedCommand::TYPE_DRAW_LIST) {
		return;
	}

	// Search for the tracker inside the draw list command and promote the required store operation(s).
	ResourceTracker **trackers = previous_draw_list_command->trackers();
	for (uint32_t i = 0; i < previous_draw_list_command->trackers_count; i++) {
		if (trackers[i] == p_resource_tracker) {
			if (p_store_color_or_depth) {
				previous_draw_list_command->store_ops()[i] = RDD::ATTACHMENT_STORE_OP_STORE;
			}
			if (p_store_stencil) {
				previous_draw_list_command->stencil_store_ops()[i] = RDD::ATTACHMENT_STORE_OP_STORE;
			}
			return;
		}
	}
}

void RenderingDeviceGraph::preserve_attachment_depth(ResourceTracker *p_resource_tracker) {
	if (!p_resource_tracker || !p_resource_tracker->is_discardable) {
		return;
	}
	ResourceTracker *search_tracker = p_resource_tracker->parent != nullptr ? p_resource_tracker->parent : p_resource_tracker;
	search_tracker->reset_if_outdated(tracking_frame);
	if (search_tracker->write_command_or_list_index < 0) {
		return;
	}
	auto promote_cmd = [&](int32_t p_cmd_idx) {
		uint32_t offset = command_data_offsets[p_cmd_idx];
		RecordedCommand *cmd = reinterpret_cast<RecordedCommand *>(&command_data[offset]);
		if (cmd->type != RecordedCommand::TYPE_DRAW_LIST) {
			return;
		}
		RecordedDrawListCommand *draw_cmd = static_cast<RecordedDrawListCommand *>(cmd);
		ResourceTracker **trackers = draw_cmd->trackers();
		for (uint32_t i = 0; i < draw_cmd->trackers_count; i++) {
			if (trackers[i] == p_resource_tracker || trackers[i] == search_tracker) {
				draw_cmd->store_ops()[i] = RDD::ATTACHMENT_STORE_OP_STORE;
				// Intentionally keep stencil_store_ops[i] = ATTACHMENT_STORE_OP_DONT_CARE.
				return;
			}
		}
	};
	if (search_tracker->write_command_list_enabled) {
		int32_t write_list_index = search_tracker->write_command_or_list_index;
		while (write_list_index >= 0) {
			const RecordedSliceListNode &node = write_slice_list_nodes[write_list_index];
			promote_cmd(node.command_index);
			write_list_index = node.next_list_index;
		}
	} else {
		promote_cmd(search_tracker->write_command_or_list_index);
	}
}

RenderingDeviceGraph::RaytracingListInstruction *RenderingDeviceGraph::_allocate_raytracing_list_instruction(uint32_t p_instruction_size) {
	uint32_t raytracing_list_data_offset = raytracing_instruction_list.data.size();
	raytracing_instruction_list.data.resize(raytracing_list_data_offset + p_instruction_size);
	return reinterpret_cast<RaytracingListInstruction *>(&raytracing_instruction_list.data[raytracing_list_data_offset]);
}

void RenderingDeviceGraph::_add_command_to_graph(ResourceTracker **p_resource_trackers, ResourceUsage *p_resource_usages, uint32_t p_resource_count, int32_t p_command_index, RecordedCommand *r_command) {
	bool same_buffer_copy = false;
	if (r_command->type == RecordedCommand::TYPE_BUFFER_COPY && p_resource_count == 2 && p_resource_trackers[0] && p_resource_trackers[0] == p_resource_trackers[1] && p_resource_usages[0] == RESOURCE_USAGE_COPY_TO && p_resource_usages[1] == RESOURCE_USAGE_COPY_FROM) {
		const auto *copy = static_cast<const RecordedBufferCopyCommand *>(r_command);
		if (copy->source.id && copy->source.id == copy->destination.id && copy->source.id == p_resource_trackers[0]->buffer_driver_id.id) {
			// One buffer is both read and written. Track it once as a writer,
			// retaining both transfer accesses before deriving any barriers.
			same_buffer_copy = true;
			p_resource_count = 1;
		}
	}
	// Assign the next stages derived from the stages the command requires first.
	r_command->next_stages = r_command->self_stages;

	if (command_label_index >= 0) {
		// If a label is active, tag the command with the label.
		r_command->label_index = command_label_index;
	}

	if (r_command->type == RecordedCommand::TYPE_CAPTURE_TIMESTAMP) {
		// All previous commands starting from the previous timestamp should be adjacent to this command.
		int32_t start_command_index = uint32_t(MAX(command_timestamp_index, 0));
		for (int32_t i = start_command_index; i < p_command_index; i++) {
			_add_adjacent_command(i, p_command_index, r_command);
		}

		// Make this command the new active timestamp command.
		command_timestamp_index = p_command_index;
	} else if (command_timestamp_index >= 0) {
		// Timestamp command should be adjacent to this command.
		_add_adjacent_command(command_timestamp_index, p_command_index, r_command);
	}

	if (command_synchronization_pending) {
		// All previous commands should be adjacent to this command.
		int32_t start_command_index = uint32_t(MAX(command_synchronization_index, 0));
		r_command->consumed_synchronization_begin = start_command_index;
		for (int32_t i = start_command_index; i < p_command_index; i++) {
			_add_adjacent_command(i, p_command_index, r_command);
		}

		command_synchronization_index = p_command_index;
		command_synchronization_pending = false;
	} else if (command_synchronization_index >= 0) {
		// Synchronization command should be adjacent to this command.
		_add_adjacent_command(command_synchronization_index, p_command_index, r_command);
	}

	for (uint32_t i = 0; i < p_resource_count; i++) {
#if defined(__GNUC__) || defined(__clang__)
		if (i + 4u < p_resource_count) {
			__builtin_prefetch(p_resource_trackers[i + 4u], 1, 1);
		}
#endif
		ResourceTracker *resource_tracker = p_resource_trackers[i];
		DEV_ASSERT(resource_tracker != nullptr);

		resource_tracker->reset_if_outdated(tracking_frame);

		resource_tracker->command_index = p_command_index;
		resource_tracker->usage_index = i;
	}

	for (uint32_t i = 0; i < p_resource_count; i++) {
#if defined(__GNUC__) || defined(__clang__)
		if (i + 4u < p_resource_count) {
			__builtin_prefetch(p_resource_trackers[i + 4u], 1, 1);
		}
#endif
		ResourceTracker *resource_tracker = p_resource_trackers[i];

		// Fast path for non-sliced pure buffer trackers (the overwhelming majority in compute/copy batches).
		if (likely(resource_tracker->parent == nullptr &&
					resource_tracker->dirty_shared_list == nullptr &&
					resource_tracker->texture_driver_id.id == 0 &&
					resource_tracker->buffer_driver_id.id != 0 &&
					!resource_tracker->write_command_list_enabled &&
					resource_tracker->read_slice_command_list_index < 0 &&
					!resource_tracker->is_discardable)) {
			const ResourceUsage new_resource_usage = p_resource_usages[i];
			bool write_usage = _is_write_usage(new_resource_usage);
			BitField<RDD::BarrierAccessBits> new_usage_access = _usage_to_access_bits(new_resource_usage);
			if (unlikely(same_buffer_copy)) {
				new_usage_access.set_flag(_usage_to_access_bits(RESOURCE_USAGE_COPY_FROM));
			}
			const bool different_usage = resource_tracker->usage != new_resource_usage;
			const int32_t prev_write_cmd = resource_tracker->write_command_or_list_index;
			if (different_usage || (write_usage && prev_write_cmd >= 0)) {
#if USE_BUFFER_BARRIERS
				_add_buffer_barrier_to_command(resource_tracker->buffer_driver_id, resource_tracker->usage_access, new_usage_access, r_command->buffer_barrier_index, r_command->buffer_barrier_count);
#endif
				r_command->memory_barrier.src_access = r_command->memory_barrier.src_access | resource_tracker->usage_access;
				r_command->memory_barrier.dst_access = r_command->memory_barrier.dst_access | new_usage_access;
			}
			resource_tracker->usage_access = new_usage_access;
			resource_tracker->current_frame_stages = resource_tracker->current_frame_stages | r_command->self_stages;
			if (!resource_tracker->previous_frame_stages.is_empty()) {
				r_command->previous_stages = r_command->previous_stages | resource_tracker->previous_frame_stages;
				resource_tracker->previous_frame_stages.clear();
			}
			if (different_usage) {
				write_usage = write_usage || driver_buffers_require_transitions;
				resource_tracker->usage = new_resource_usage;
			}
			if (prev_write_cmd >= 0) {
				if (unlikely(prev_write_cmd == p_command_index)) {
					ERR_FAIL_MSG("Command can't have itself as a dependency.");
				} else {
					_add_adjacent_command(prev_write_cmd, p_command_index, r_command);
				}
			}
			if (write_usage) {
				resource_tracker->write_command_or_list_index = p_command_index;
				int32_t read_full_command_list_index = resource_tracker->read_full_command_list_index;
				while (read_full_command_list_index >= 0) {
					const RecordedCommandListNode &node = command_list_nodes[read_full_command_list_index];
					const int32_t read_full_command_index = node.command_index;
					const int32_t read_full_next_index = node.next_list_index;
					if (unlikely(read_full_command_index == p_command_index)) {
						ERR_FAIL_MSG("Command can't have itself as a dependency.");
					} else {
						_add_adjacent_command(read_full_command_index, p_command_index, r_command);
					}
					read_full_command_list_index = read_full_next_index;
				}
				resource_tracker->read_full_command_list_index = -1;
			} else {
				resource_tracker->read_full_command_list_index = _add_to_command_list(p_command_index, resource_tracker->read_full_command_list_index);
			}
			continue;
		}

		const RDD::TextureSubresourceRange &subresources = resource_tracker->texture_subresources;
		const Rect2i resource_tracker_rect(subresources.base_mipmap, subresources.base_layer, subresources.mipmap_count, subresources.layer_count);
		Rect2i search_tracker_rect = resource_tracker_rect;

		ResourceUsage new_resource_usage = p_resource_usages[i];
		bool write_usage = _is_write_usage(new_resource_usage);
		BitField<RDD::BarrierAccessBits> new_usage_access = _usage_to_access_bits(new_resource_usage);
		if (same_buffer_copy) {
			new_usage_access.set_flag(_usage_to_access_bits(RESOURCE_USAGE_COPY_FROM));
		}
		bool is_resource_a_slice = resource_tracker->parent != nullptr;
		if (is_resource_a_slice) {
			// This resource depends on a parent resource.
			resource_tracker->parent->reset_if_outdated(tracking_frame);

			// Quit early if the parent is already in this command.
			if (resource_tracker->parent->command_index == p_command_index) {
				DEV_ASSERT(resource_tracker->parent->usage_index != UINT32_MAX);

				ERR_FAIL_COND_MSG(p_resource_usages[resource_tracker->parent->usage_index] != new_resource_usage, "Using a full texture and its slices at the same time with different usages is not allowed.");

				continue;
			}

			if (resource_tracker->texture_slice_command_index != p_command_index) {
				// Indicate this slice has been used by this command.
				resource_tracker->texture_slice_command_index = p_command_index;
			}

			if (resource_tracker->parent->usage == RESOURCE_USAGE_NONE) {
				if (resource_tracker->parent->texture_driver_id.id != 0) {
					// If the resource is a texture, we transition it entirely to the layout determined by the first slice that uses it.
					_add_texture_barrier_to_command(resource_tracker->parent->texture_driver_id, RDD::BarrierAccessBits(0), new_usage_access, RDG::RESOURCE_USAGE_NONE, new_resource_usage, resource_tracker->parent->texture_subresources, command_normalization_barriers, r_command->normalization_barrier_index, r_command->normalization_barrier_count);
				}

				// If the parent hasn't been used yet, we assign the usage of the slice to the entire resource.
				resource_tracker->parent->usage = new_resource_usage;

				// Also assign the usage to the slice and consider it a write operation. Consider the parent's current usage access as its own.
				resource_tracker->usage = new_resource_usage;
				resource_tracker->usage_access = resource_tracker->parent->usage_access;
				write_usage = true;

				// Indicate the area that should be tracked is the entire resource.
				const RDD::TextureSubresourceRange &parent_subresources = resource_tracker->parent->texture_subresources;
				search_tracker_rect = Rect2i(parent_subresources.base_mipmap, parent_subresources.base_layer, parent_subresources.mipmap_count, parent_subresources.layer_count);
			} else if (resource_tracker->in_parent_dirty_list) {
				if (resource_tracker->parent->usage == new_resource_usage) {
					// The slice will be transitioned to the resource of the parent and can be deleted from the dirty list.
					ResourceTracker *previous_tracker = nullptr;
					ResourceTracker *current_tracker = resource_tracker->parent->dirty_shared_list;
					bool initialized_dirty_rect = false;
					while (current_tracker != nullptr) {
						current_tracker->reset_if_outdated(tracking_frame);

						if (current_tracker == resource_tracker) {
							current_tracker->in_parent_dirty_list = false;

							if (previous_tracker != nullptr) {
								previous_tracker->next_shared = current_tracker->next_shared;
							} else {
								resource_tracker->parent->dirty_shared_list = current_tracker->next_shared;
							}

							current_tracker = current_tracker->next_shared;
						} else {
							if (initialized_dirty_rect) {
								resource_tracker->parent->texture_slice_or_dirty_rect = resource_tracker->parent->texture_slice_or_dirty_rect.merge(current_tracker->texture_slice_or_dirty_rect);
							} else {
								resource_tracker->parent->texture_slice_or_dirty_rect = current_tracker->texture_slice_or_dirty_rect;
								initialized_dirty_rect = true;
							}

							previous_tracker = current_tracker;
							current_tracker = current_tracker->next_shared;
						}
					}
				}
			} else {
				if (resource_tracker->parent->dirty_shared_list != nullptr && resource_tracker->parent->texture_slice_or_dirty_rect.intersects(resource_tracker->texture_slice_or_dirty_rect)) {
					// There's an intersection with the current dirty area of the parent and the slice. We must verify if the intersection is against a slice
					// that was used in this command or not. Any slice we can find that wasn't used by this command must be reverted to the layout of the parent.
					ResourceTracker *previous_tracker = nullptr;
					ResourceTracker *current_tracker = resource_tracker->parent->dirty_shared_list;
					bool initialized_dirty_rect = false;
					while (current_tracker != nullptr) {
						current_tracker->reset_if_outdated(tracking_frame);

						if (current_tracker->texture_slice_or_dirty_rect.intersects(resource_tracker->texture_slice_or_dirty_rect)) {
							if (current_tracker->command_frame == tracking_frame && current_tracker->texture_slice_command_index == p_command_index) {
								ERR_FAIL_MSG("Texture slices that overlap can't be used in the same command.");
							} else {
								// Delete the slice from the dirty list and revert it to the usage of the parent.
								if (current_tracker->texture_driver_id.id != 0) {
									_add_texture_barrier_to_command(current_tracker->texture_driver_id, current_tracker->usage_access, new_usage_access, current_tracker->usage, resource_tracker->parent->usage, current_tracker->texture_subresources, command_normalization_barriers, r_command->normalization_barrier_index, r_command->normalization_barrier_count);

									// Merge the area of the slice with the current tracking area of the command and indicate it's a write usage as well.
									search_tracker_rect = search_tracker_rect.merge(current_tracker->texture_slice_or_dirty_rect);
									write_usage = true;
								}

								current_tracker->in_parent_dirty_list = false;

								if (previous_tracker != nullptr) {
									previous_tracker->next_shared = current_tracker->next_shared;
								} else {
									resource_tracker->parent->dirty_shared_list = current_tracker->next_shared;
								}

								current_tracker = current_tracker->next_shared;
							}
						} else {
							// Recalculate the dirty rect of the parent so the deleted slices are excluded.
							if (initialized_dirty_rect) {
								resource_tracker->parent->texture_slice_or_dirty_rect = resource_tracker->parent->texture_slice_or_dirty_rect.merge(current_tracker->texture_slice_or_dirty_rect);
							} else {
								resource_tracker->parent->texture_slice_or_dirty_rect = current_tracker->texture_slice_or_dirty_rect;
								initialized_dirty_rect = true;
							}

							previous_tracker = current_tracker;
							current_tracker = current_tracker->next_shared;
						}
					}
				}

				// If it wasn't in the list, assume the usage is the same as the parent. Consider the parent's current usage access as its own.
				resource_tracker->usage = resource_tracker->parent->usage;
				resource_tracker->usage_access = resource_tracker->parent->usage_access;

				if (resource_tracker->usage != new_resource_usage) {
					// Insert to the dirty list if the requested usage is different.
					resource_tracker->next_shared = resource_tracker->parent->dirty_shared_list;
					resource_tracker->parent->dirty_shared_list = resource_tracker;
					resource_tracker->in_parent_dirty_list = true;
					if (resource_tracker->parent->dirty_shared_list != nullptr) {
						resource_tracker->parent->texture_slice_or_dirty_rect = resource_tracker->parent->texture_slice_or_dirty_rect.merge(resource_tracker->texture_slice_or_dirty_rect);
					} else {
						resource_tracker->parent->texture_slice_or_dirty_rect = resource_tracker->texture_slice_or_dirty_rect;
					}
				}
			}
		} else {
			ResourceTracker *current_tracker = resource_tracker->dirty_shared_list;
			if (current_tracker != nullptr) {
				// Consider the usage as write if we must transition any of the slices.
				write_usage = true;
			}

			while (current_tracker != nullptr) {
				current_tracker->reset_if_outdated(tracking_frame);

				if (current_tracker->texture_driver_id.id != 0) {
					// Transition all slices to the layout of the parent resource.
					_add_texture_barrier_to_command(current_tracker->texture_driver_id, current_tracker->usage_access, new_usage_access, current_tracker->usage, resource_tracker->usage, current_tracker->texture_subresources, command_normalization_barriers, r_command->normalization_barrier_index, r_command->normalization_barrier_count);
				}

				current_tracker->in_parent_dirty_list = false;
				current_tracker = current_tracker->next_shared;
			}

			resource_tracker->dirty_shared_list = nullptr;
		}

		// Use the resource's parent tracker directly for all search operations.
		bool resource_has_parent = resource_tracker->parent != nullptr;
		ResourceTracker *search_tracker = resource_has_parent ? resource_tracker->parent : resource_tracker;
		bool different_usage = resource_tracker->usage != new_resource_usage;
		bool write_usage_after_write = (write_usage && search_tracker->write_command_or_list_index >= 0);
		if (different_usage || write_usage_after_write) {
			// A barrier must be pushed if the usage is different of it's a write usage and there was already a command that wrote to this resource previously.
			if (resource_tracker->texture_driver_id.id != 0) {
				if (resource_tracker->usage_access.is_empty()) {
					// FIXME: If the tracker does not know the previous type of usage, assume the generic memory write one.
					// Tracking access bits across texture slices can be tricky, so this failsafe can be removed once that's improved.
					resource_tracker->usage_access = RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT;
				}

				_add_texture_barrier_to_command(resource_tracker->texture_driver_id, resource_tracker->usage_access, new_usage_access, resource_tracker->usage, new_resource_usage, resource_tracker->texture_subresources, command_transition_barriers, r_command->transition_barrier_index, r_command->transition_barrier_count);
			} else if (resource_tracker->buffer_driver_id.id != 0) {
#if USE_BUFFER_BARRIERS
				if (driver_buffers_require_transitions) {
					_add_buffer_barrier_to_command(resource_tracker->buffer_driver_id, resource_tracker->usage_access, new_usage_access, r_command->buffer_barrier_index, r_command->buffer_barrier_count);
				}
#endif
				// Memory barriers are pushed regardless of buffer barriers being used or not.
				r_command->memory_barrier.src_access = r_command->memory_barrier.src_access | resource_tracker->usage_access;
				r_command->memory_barrier.dst_access = r_command->memory_barrier.dst_access | new_usage_access;
			} else if (resource_tracker->acceleration_structure_driver_id.id != 0) {
				// Make sure the acceleration structure has been built before accessing it from raytracing shaders.
				_add_acceleration_structure_barrier_to_command(resource_tracker->acceleration_structure_driver_id, resource_tracker->usage_access, new_usage_access, command_acceleration_structure_barriers, r_command->acceleration_structure_barrier_index, r_command->acceleration_structure_barrier_count);
				r_command->memory_barrier.src_access = r_command->memory_barrier.src_access | resource_tracker->usage_access;
				r_command->memory_barrier.dst_access = r_command->memory_barrier.dst_access | new_usage_access;
			} else {
				DEV_ASSERT(false && "Resource tracker does not contain a valid buffer or texture ID.");
			}
		}

		// Always update the access of the tracker according to the latest usage.
		resource_tracker->usage_access = new_usage_access;

		// Always accumulate the stages of the tracker with the commands that use it.
		search_tracker->current_frame_stages = search_tracker->current_frame_stages | r_command->self_stages;

		if (!search_tracker->previous_frame_stages.is_empty()) {
			// Add to the command the stages the tracker was used on in the previous frame.
			r_command->previous_stages = r_command->previous_stages | search_tracker->previous_frame_stages;
			search_tracker->previous_frame_stages.clear();
		}

		if (different_usage) {
			// Even if the usage of the resource isn't a write usage explicitly, a different usage implies a transition and it should therefore be considered a write.
			// In the case of buffers however, this is not exactly necessary if the driver does not consider different buffer usages as different states.
			write_usage = write_usage || bool(resource_tracker->texture_driver_id) || driver_buffers_require_transitions;
			resource_tracker->usage = new_resource_usage;
		}

		bool write_usage_has_partial_coverage = !different_usage && _check_command_partial_coverage(resource_tracker, p_command_index);
		if (search_tracker->write_command_or_list_index >= 0) {
			if (search_tracker->write_command_list_enabled) {
				// Make this command adjacent to any commands that wrote to this resource and intersect with the slice if it applies.
				// For buffers or textures that never use slices, this list will only be one element long at most.
				int32_t previous_write_list_index = -1;
				int32_t write_list_index = search_tracker->write_command_or_list_index;
				while (write_list_index >= 0) {
					const RecordedSliceListNode &write_list_node = write_slice_list_nodes[write_list_index];
					if (!resource_has_parent || search_tracker_rect.intersects(write_list_node.subresources)) {
						if (write_list_node.command_index == p_command_index) {
							ERR_FAIL_COND_MSG(!resource_has_parent, "Command can't have itself as a dependency.");
						} else if (!write_list_node.partial_coverage || _check_command_intersection(resource_tracker, write_list_node.command_index, p_command_index)) {
							_check_discardable_attachment_dependency(search_tracker, write_list_node.command_index, p_command_index);

							// Command is dependent on this command. Add this command to the adjacency list of the write command.
							_add_adjacent_command(write_list_node.command_index, p_command_index, r_command);

							if (resource_has_parent && write_usage && search_tracker_rect.encloses(write_list_node.subresources) && !write_usage_has_partial_coverage) {
								// Eliminate redundant writes from the list.
								if (previous_write_list_index >= 0) {
									RecordedSliceListNode &previous_list_node = write_slice_list_nodes[previous_write_list_index];
									previous_list_node.next_list_index = write_list_node.next_list_index;
								} else {
									search_tracker->write_command_or_list_index = write_list_node.next_list_index;
								}

								write_list_index = write_list_node.next_list_index;
								continue;
							}
						}
					}

					previous_write_list_index = write_list_index;
					write_list_index = write_list_node.next_list_index;
				}
			} else {
				// The index is just the latest command index that wrote to the resource.
				if (search_tracker->write_command_or_list_index == p_command_index) {
					ERR_FAIL_MSG("Command can't have itself as a dependency.");
				} else {
					_check_discardable_attachment_dependency(search_tracker, search_tracker->write_command_or_list_index, p_command_index);
					_add_adjacent_command(search_tracker->write_command_or_list_index, p_command_index, r_command);
				}
			}
		}

		if (write_usage) {
			bool use_write_list = resource_has_parent || write_usage_has_partial_coverage;
			if (use_write_list) {
				if (!search_tracker->write_command_list_enabled && search_tracker->write_command_or_list_index >= 0) {
					// Write command list was not being used but there was a write command recorded. Add a new node with the entire parent resource's subresources and the recorded command index to the list.
					const RDD::TextureSubresourceRange &tracker_subresources = search_tracker->texture_subresources;
					Rect2i tracker_rect(tracker_subresources.base_mipmap, tracker_subresources.base_layer, tracker_subresources.mipmap_count, tracker_subresources.layer_count);
					search_tracker->write_command_or_list_index = _add_to_write_list(search_tracker->write_command_or_list_index, tracker_rect, -1, false);
				}

				search_tracker->write_command_or_list_index = _add_to_write_list(p_command_index, search_tracker_rect, search_tracker->write_command_or_list_index, write_usage_has_partial_coverage);
				search_tracker->write_command_list_enabled = true;
			} else {
				search_tracker->write_command_or_list_index = p_command_index;
				search_tracker->write_command_list_enabled = false;
			}

			// We add this command to the adjacency list of all commands that were reading from the entire resource.
			int32_t read_full_command_list_index = search_tracker->read_full_command_list_index;
			while (read_full_command_list_index >= 0) {
				int32_t read_full_command_index = command_list_nodes[read_full_command_list_index].command_index;
				int32_t read_full_next_index = command_list_nodes[read_full_command_list_index].next_list_index;
				if (read_full_command_index == p_command_index) {
					if (!resource_has_parent) {
						// Only slices are allowed to be in different usages in the same command as they are guaranteed to have no overlap in the same command.
						ERR_FAIL_MSG("Command can't have itself as a dependency.");
					}
				} else {
					// Add this command to the adjacency list of each command that was reading this resource.
					_add_adjacent_command(read_full_command_index, p_command_index, r_command);
				}

				read_full_command_list_index = read_full_next_index;
			}

			if (!use_write_list) {
				// Clear the full list if this resource is not a slice.
				search_tracker->read_full_command_list_index = -1;
			}

			// We add this command to the adjacency list of all commands that were reading from resource slices.
			int32_t previous_slice_command_list_index = -1;
			int32_t read_slice_command_list_index = search_tracker->read_slice_command_list_index;
			while (read_slice_command_list_index >= 0) {
				const RecordedSliceListNode &read_list_node = read_slice_list_nodes[read_slice_command_list_index];
				if (!use_write_list || search_tracker_rect.encloses(read_list_node.subresources)) {
					if (previous_slice_command_list_index >= 0) {
						// Erase this element and connect the previous one to the next element.
						read_slice_list_nodes[previous_slice_command_list_index].next_list_index = read_list_node.next_list_index;
					} else {
						// Erase this element from the head of the list.
						DEV_ASSERT(search_tracker->read_slice_command_list_index == read_slice_command_list_index);
						search_tracker->read_slice_command_list_index = read_list_node.next_list_index;
					}

					// Advance to the next element.
					read_slice_command_list_index = read_list_node.next_list_index;
				} else {
					previous_slice_command_list_index = read_slice_command_list_index;
					read_slice_command_list_index = read_list_node.next_list_index;
				}

				if (!resource_has_parent || search_tracker_rect.intersects(read_list_node.subresources)) {
					// Add this command to the adjacency list of each command that was reading this resource.
					// We only add the dependency if there's an intersection between slices or this resource isn't a slice.
					_add_adjacent_command(read_list_node.command_index, p_command_index, r_command);
				}
			}
		} else if (resource_has_parent) {
			// We add a read dependency to the tracker to indicate this command reads from the resource slice.
			search_tracker->read_slice_command_list_index = _add_to_slice_read_list(p_command_index, resource_tracker_rect, search_tracker->read_slice_command_list_index);
		} else {
			// We add a read dependency to the tracker to indicate this command reads from the entire resource.
			search_tracker->read_full_command_list_index = _add_to_command_list(p_command_index, search_tracker->read_full_command_list_index);
		}
	}
}

void RenderingDeviceGraph::_add_texture_barrier_to_command(RDD::TextureID p_texture_id, BitField<RDD::BarrierAccessBits> p_src_access, BitField<RDD::BarrierAccessBits> p_dst_access, ResourceUsage p_prev_usage, ResourceUsage p_next_usage, RDD::TextureSubresourceRange p_subresources, LocalVector<RDD::TextureBarrier> &r_barrier_vector, int32_t &r_barrier_index, int32_t &r_barrier_count) {
	if (!driver_honors_barriers) {
		return;
	}
	if (driver_uses_level_fences) {
		r_barrier_count++;
		return;
	}

	if (r_barrier_index < 0) {
		r_barrier_index = r_barrier_vector.size();
	}

	RDD::TextureBarrier texture_barrier;
	texture_barrier.texture = p_texture_id;
	texture_barrier.src_access = p_src_access;
	texture_barrier.dst_access = p_dst_access;
	texture_barrier.prev_layout = _usage_to_image_layout(p_prev_usage);
	texture_barrier.next_layout = _usage_to_image_layout(p_next_usage);
	texture_barrier.subresources = p_subresources;
	r_barrier_vector.push_back(texture_barrier);
	r_barrier_count++;
}

#if USE_BUFFER_BARRIERS
void RenderingDeviceGraph::_add_buffer_barrier_to_command(RDD::BufferID p_buffer_id, BitField<RDD::BarrierAccessBits> p_src_access, BitField<RDD::BarrierAccessBits> p_dst_access, int32_t &r_barrier_index, int32_t &r_barrier_count) {
	if (!driver_honors_barriers || driver_uses_level_fences) {
		return;
	}

	if (r_barrier_index < 0) {
		r_barrier_index = command_buffer_barriers.size();
	}

	RDD::BufferBarrier buffer_barrier;
	buffer_barrier.buffer = p_buffer_id;
	buffer_barrier.src_access = p_src_access;
	buffer_barrier.dst_access = p_dst_access;
	buffer_barrier.offset = 0;
	buffer_barrier.size = RDD::BUFFER_WHOLE_SIZE;
	command_buffer_barriers.push_back(buffer_barrier);
	r_barrier_count++;
}
#endif

void RenderingDeviceGraph::_add_acceleration_structure_barrier_to_command(RDD::AccelerationStructureID p_acceleration_structure_id, BitField<RDD::BarrierAccessBits> p_src_access, BitField<RDD::BarrierAccessBits> p_dst_access, LocalVector<RDD::AccelerationStructureBarrier> &r_barrier_vector, int32_t &r_barrier_index, int32_t &r_barrier_count) {
	if (!driver_honors_barriers) {
		return;
	}
	if (driver_uses_level_fences) {
		r_barrier_count++;
		return;
	}

	if (r_barrier_index < 0) {
		r_barrier_index = r_barrier_vector.size();
	}

	RDD::AccelerationStructureBarrier accel_barrier;
	accel_barrier.acceleration_structure = p_acceleration_structure_id;
	accel_barrier.src_access = p_src_access;
	accel_barrier.dst_access = p_dst_access;
	accel_barrier.offset = 0;
	accel_barrier.size = RDD::BUFFER_WHOLE_SIZE;
	r_barrier_vector.push_back(accel_barrier);
	r_barrier_count++;
}

void RenderingDeviceGraph::_run_raytracing_list_command(RDD::CommandBufferID p_command_buffer, const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(RaytracingListInstruction)) <= p_instruction_data_size);

		const RaytracingListInstruction *instruction = reinterpret_cast<const RaytracingListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case RaytracingListInstruction::TYPE_BIND_PIPELINE: {
				const RaytracingListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const RaytracingListBindPipelineInstruction *>(instruction);
				driver->command_bind_raytracing_pipeline(p_command_buffer, bind_pipeline_instruction->pipeline);
				instruction_data_cursor += sizeof(RaytracingListBindPipelineInstruction);
			} break;
			case RaytracingListInstruction::TYPE_BIND_UNIFORM_SET: {
				const RaytracingListBindUniformSetInstruction *bind_uniform_set_instruction = reinterpret_cast<const RaytracingListBindUniformSetInstruction *>(instruction);
				driver->command_bind_raytracing_uniform_set(p_command_buffer, bind_uniform_set_instruction->uniform_set, bind_uniform_set_instruction->shader, bind_uniform_set_instruction->set_index);
				instruction_data_cursor += sizeof(RaytracingListBindUniformSetInstruction);
			} break;
			case RaytracingListInstruction::TYPE_TRACE_RAYS: {
				const RaytracingListTraceRaysInstruction *trace_rays_instruction = reinterpret_cast<const RaytracingListTraceRaysInstruction *>(instruction);
				driver->command_trace_rays(p_command_buffer, trace_rays_instruction->raygen_sbt, trace_rays_instruction->miss_sbt, trace_rays_instruction->hit_sbt, trace_rays_instruction->width, trace_rays_instruction->height, trace_rays_instruction->depth);
				instruction_data_cursor += sizeof(RaytracingListTraceRaysInstruction);
			} break;
			case RaytracingListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const RaytracingListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const RaytracingListSetPushConstantInstruction *>(instruction);
				const VectorView push_constant_data_view(reinterpret_cast<const uint32_t *>(set_push_constant_instruction->data()), set_push_constant_instruction->size / sizeof(uint32_t));
				driver->command_bind_push_constants(p_command_buffer, set_push_constant_instruction->shader, 0, push_constant_data_view);
				instruction_data_cursor += sizeof(RaytracingListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case RaytracingListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const RaytracingListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const RaytracingListUniformSetPrepareForUseInstruction *>(instruction);
				driver->command_uniform_set_prepare_for_use(p_command_buffer, uniform_set_prepare_for_use_instruction->uniform_set, uniform_set_prepare_for_use_instruction->shader, uniform_set_prepare_for_use_instruction->set_index);
				instruction_data_cursor += sizeof(RaytracingListUniformSetPrepareForUseInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown raytracing list instruction type.");
				return;
		}
	}
}

bool RenderingDeviceGraph::_run_compute_list_command(RDD::CommandBufferID &r_command_buffer, CommandBufferPool &r_command_buffer_pool, int32_t &r_current_label_index, int32_t &r_current_label_level, bool &r_compute_pass_open, const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
	struct TrackedUniformSetBind {
		const ComputeListBindUniformSetsInstruction *inst = nullptr;
		uint32_t mask = 0;
	};
	constexpr uint32_t MAX_TRACKED_SET_BINDS = 32u;
	RDD::PipelineID bound_pipeline;
	TrackedUniformSetBind tracked_set_binds[MAX_TRACKED_SET_BINDS];
	uint32_t tracked_set_bind_count = 0u;
	const ComputeListSetPushConstantInstruction *bound_push_constant = nullptr;

	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(ComputeListInstruction)) <= p_instruction_data_size);

		const ComputeListInstruction *instruction = reinterpret_cast<const ComputeListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case ComputeListInstruction::TYPE_BIND_PIPELINE: {
				const ComputeListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const ComputeListBindPipelineInstruction *>(instruction);
				driver->command_bind_compute_pipeline(r_command_buffer, bind_pipeline_instruction->pipeline);
				if (bind_pipeline_instruction->pipeline != bound_pipeline) {
					bound_pipeline = bind_pipeline_instruction->pipeline;
					bound_push_constant = nullptr;
				}
				instruction_data_cursor += sizeof(ComputeListBindPipelineInstruction);
			} break;
			case ComputeListInstruction::TYPE_BIND_UNIFORM_SETS: {
				const ComputeListBindUniformSetsInstruction *bind_uniform_sets_instruction = reinterpret_cast<const ComputeListBindUniformSetsInstruction *>(instruction);
				driver->command_bind_compute_uniform_sets(r_command_buffer, VectorView<RDD::UniformSetID>(bind_uniform_sets_instruction->uniform_set_ids(), bind_uniform_sets_instruction->set_count), bind_uniform_sets_instruction->shader, bind_uniform_sets_instruction->first_set_index, bind_uniform_sets_instruction->set_count, bind_uniform_sets_instruction->dynamic_offsets_mask);
				const uint32_t first_set = bind_uniform_sets_instruction->first_set_index;
				const uint32_t set_count = bind_uniform_sets_instruction->set_count;
				if (set_count > 0u && first_set < 32u && set_count <= 32u - first_set) {
					const uint32_t bind_mask = (set_count == 32u) ? UINT32_MAX : (((1u << set_count) - 1u) << first_set);
					uint32_t write_idx = 0u;
					for (uint32_t s = 0u; s < tracked_set_bind_count; ++s) {
						tracked_set_binds[s].mask &= ~bind_mask;
						if (tracked_set_binds[s].mask != 0u) {
							tracked_set_binds[write_idx++] = tracked_set_binds[s];
						}
					}
					if (write_idx < MAX_TRACKED_SET_BINDS) {
						tracked_set_binds[write_idx].inst = bind_uniform_sets_instruction;
						tracked_set_binds[write_idx].mask = bind_mask;
						tracked_set_bind_count = write_idx + 1u;
					} else {
						tracked_set_bind_count = write_idx;
					}
				}
				instruction_data_cursor += sizeof(ComputeListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * bind_uniform_sets_instruction->set_count;
			} break;
			case ComputeListInstruction::TYPE_DISPATCH: {
				const ComputeListDispatchInstruction *dispatch_instruction = reinterpret_cast<const ComputeListDispatchInstruction *>(instruction);
				driver->command_compute_dispatch(r_command_buffer, dispatch_instruction->x_groups, dispatch_instruction->y_groups, dispatch_instruction->z_groups);
				++workarounds_state.cb_compute_dispatch_count;
				instruction_data_cursor += sizeof(ComputeListDispatchInstruction);
			} break;
			case ComputeListInstruction::TYPE_DISPATCH_INDIRECT: {
				const ComputeListDispatchIndirectInstruction *dispatch_indirect_instruction = reinterpret_cast<const ComputeListDispatchIndirectInstruction *>(instruction);
				driver->command_compute_dispatch_indirect(r_command_buffer, dispatch_indirect_instruction->buffer, dispatch_indirect_instruction->offset);
				++workarounds_state.cb_compute_dispatch_count;
				instruction_data_cursor += sizeof(ComputeListDispatchIndirectInstruction);
			} break;
			case ComputeListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const ComputeListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const ComputeListSetPushConstantInstruction *>(instruction);
				const VectorView push_constant_data_view(reinterpret_cast<const uint32_t *>(set_push_constant_instruction->data()), set_push_constant_instruction->size / sizeof(uint32_t));
				driver->command_bind_push_constants(r_command_buffer, set_push_constant_instruction->shader, 0, push_constant_data_view);
				bound_push_constant = set_push_constant_instruction;
				instruction_data_cursor += sizeof(ComputeListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case ComputeListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const ComputeListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const ComputeListUniformSetPrepareForUseInstruction *>(instruction);
				driver->command_uniform_set_prepare_for_use(r_command_buffer, uniform_set_prepare_for_use_instruction->uniform_set, uniform_set_prepare_for_use_instruction->shader, uniform_set_prepare_for_use_instruction->set_index);
				instruction_data_cursor += sizeof(ComputeListUniformSetPrepareForUseInstruction);
			} break;
			case ComputeListInstruction::TYPE_MEMORY_BARRIER:
			case ComputeListInstruction::TYPE_MEMORY_BARRIER_COMPUTE_ONLY: {
				const uint32_t next_cursor = GRAPH_ALIGN(instruction_data_cursor + sizeof(ComputeListInstruction));
				if (_cb_exceeds_compute_budget() && next_cursor < p_instruction_data_size) {
					// Intra-list wave-level command buffer split: keeps precompiled super-wave
					// compute lists within the Adreno barrier/dispatch budget. Semaphore chaining
					// across vkQueueSubmit provides a full execution + memory dependency, so the
					// redundant barrier at the split boundary is elided.
					if (!_split_command_buffer(r_command_buffer, r_command_buffer_pool, r_current_label_index, r_current_label_level, r_compute_pass_open, true)) {
						return false;
					}
					driver->command_group_begin(r_command_buffer);
					driver->command_begin_compute_pass(r_command_buffer);
					r_compute_pass_open = true;

					// Restore active compute bindings only when the stream after the barrier
					// does not immediately re-bind pipeline + set 0 (wave levels are self-contained).
					const ComputeListInstruction *next_inst = reinterpret_cast<const ComputeListInstruction *>(&p_instruction_data[next_cursor]);
					const bool next_binds_pipeline = (next_inst->type == ComputeListInstruction::TYPE_BIND_PIPELINE);
					bool needs_set_replay = !next_binds_pipeline;
					if (next_binds_pipeline) {
						const uint32_t after_bind_cursor = GRAPH_ALIGN(next_cursor + sizeof(ComputeListBindPipelineInstruction));
						if (after_bind_cursor < p_instruction_data_size) {
							const ComputeListInstruction *after_bind_inst = reinterpret_cast<const ComputeListInstruction *>(&p_instruction_data[after_bind_cursor]);
							if (after_bind_inst->type != ComputeListInstruction::TYPE_BIND_UNIFORM_SETS ||
									reinterpret_cast<const ComputeListBindUniformSetsInstruction *>(after_bind_inst)->first_set_index != 0u) {
								needs_set_replay = true;
							}
						}
					}
					if (!next_binds_pipeline && bound_pipeline) {
						driver->command_bind_compute_pipeline(r_command_buffer, bound_pipeline);
					}
					if (needs_set_replay) {
						for (uint32_t s = 0u; s < tracked_set_bind_count; ++s) {
							const ComputeListBindUniformSetsInstruction *set_inst = tracked_set_binds[s].inst;
							driver->command_bind_compute_uniform_sets(r_command_buffer, VectorView<RDD::UniformSetID>(set_inst->uniform_set_ids(), set_inst->set_count), set_inst->shader, set_inst->first_set_index, set_inst->set_count, set_inst->dynamic_offsets_mask);
						}
					}
					if (!next_binds_pipeline && bound_push_constant != nullptr) {
						const VectorView push_constant_data_view(reinterpret_cast<const uint32_t *>(bound_push_constant->data()), bound_push_constant->size / sizeof(uint32_t));
						driver->command_bind_push_constants(r_command_buffer, bound_push_constant->shader, 0, push_constant_data_view);
					}
				} else if (instruction->type == ComputeListInstruction::TYPE_MEMORY_BARRIER) {
					driver->command_compute_memory_barrier(r_command_buffer);
					++workarounds_state.cb_barrier_count;
				} else {
					driver->command_compute_memory_barrier_compute_only(r_command_buffer);
					++workarounds_state.cb_barrier_count;
				}
				instruction_data_cursor += sizeof(ComputeListInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown compute list instruction type.");
				return true;
		}

		instruction_data_cursor = GRAPH_ALIGN(instruction_data_cursor);
	}
	return true;
}

void RenderingDeviceGraph::_get_draw_list_render_pass_and_framebuffer(const RecordedDrawListCommand *p_draw_list_command, RDD::RenderPassID &r_render_pass, RDD::FramebufferID &r_framebuffer) {
	DEV_ASSERT(p_draw_list_command->trackers_count <= 21 && "Max number of attachments that can be encoded into the key.");

	// Build a unique key from the load/store and stencil load/store ops for each attachment.
	const RDD::AttachmentLoadOp *load_ops = p_draw_list_command->load_ops();
	const RDD::AttachmentStoreOp *store_ops = p_draw_list_command->store_ops();
	const RDD::AttachmentLoadOp *stencil_load_ops = p_draw_list_command->stencil_load_ops();
	const RDD::AttachmentStoreOp *stencil_store_ops = p_draw_list_command->stencil_store_ops();
	FramebufferStorageKey key;
	for (uint32_t i = 0; i < p_draw_list_command->trackers_count; i++) {
		key.ops |= uint64_t(load_ops[i]) << (i * 3);
		key.ops |= uint64_t(store_ops[i]) << (i * 3 + 2);
		key.stencil_ops |= uint64_t(stencil_load_ops[i]) << (i * 3);
		key.stencil_ops |= uint64_t(stencil_store_ops[i]) << (i * 3 + 2);
	}

	// Check the storage map if the render pass and the framebuffer needs to be created.
	FramebufferCache *framebuffer_cache = p_draw_list_command->framebuffer_cache;
	HashMap<FramebufferStorageKey, FramebufferStorage, FramebufferStorageKeyHasher>::Iterator it = framebuffer_cache->storage_map.find(key);
	if (it == framebuffer_cache->storage_map.end()) {
		FramebufferStorage storage;
		VectorView<RDD::AttachmentLoadOp> load_ops_view(load_ops, p_draw_list_command->trackers_count);
		VectorView<RDD::AttachmentStoreOp> store_ops_view(store_ops, p_draw_list_command->trackers_count);
		VectorView<RDD::AttachmentLoadOp> stencil_load_ops_view(stencil_load_ops, p_draw_list_command->trackers_count);
		VectorView<RDD::AttachmentStoreOp> stencil_store_ops_view(stencil_store_ops, p_draw_list_command->trackers_count);
		storage.render_pass = render_pass_creation_function(driver, load_ops_view, store_ops_view, stencil_load_ops_view, stencil_store_ops_view, framebuffer_cache->render_pass_creation_user_data);
		ERR_FAIL_COND(!storage.render_pass);

		storage.framebuffer = driver->framebuffer_create(storage.render_pass, framebuffer_cache->textures, framebuffer_cache->width, framebuffer_cache->height);
		if (!storage.framebuffer) {
			// The cache takes ownership only after both allocations succeed.
			driver->render_pass_free(storage.render_pass);
		}
		ERR_FAIL_COND(!storage.framebuffer);

		it = framebuffer_cache->storage_map.insert(key, storage);
	}

	r_render_pass = it->value.render_pass;
	r_framebuffer = it->value.framebuffer;
}

#if PRINT_DRAW_LIST_STATS
static uint32_t draw_list_total_size = 0;
#endif

void RenderingDeviceGraph::_run_draw_list_command(RDD::CommandBufferID p_command_buffer, const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
#if PRINT_DRAW_LIST_STATS
	draw_list_total_size += p_instruction_data_size;
#endif

	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(DrawListInstruction)) <= p_instruction_data_size);

		const DrawListInstruction *instruction = reinterpret_cast<const DrawListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case DrawListInstruction::TYPE_BIND_INDEX_BUFFER: {
				const DrawListBindIndexBufferInstruction *bind_index_buffer_instruction = reinterpret_cast<const DrawListBindIndexBufferInstruction *>(instruction);
				driver->command_render_bind_index_buffer(p_command_buffer, bind_index_buffer_instruction->buffer, bind_index_buffer_instruction->format, bind_index_buffer_instruction->offset);
				instruction_data_cursor += sizeof(DrawListBindIndexBufferInstruction);
			} break;
			case DrawListInstruction::TYPE_BIND_PIPELINE: {
				const DrawListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const DrawListBindPipelineInstruction *>(instruction);
				driver->command_bind_render_pipeline(p_command_buffer, bind_pipeline_instruction->pipeline);
				instruction_data_cursor += sizeof(DrawListBindPipelineInstruction);
			} break;
			case DrawListInstruction::TYPE_BIND_UNIFORM_SETS: {
				const DrawListBindUniformSetsInstruction *bind_uniform_sets_instruction = reinterpret_cast<const DrawListBindUniformSetsInstruction *>(instruction);
				driver->command_bind_render_uniform_sets(p_command_buffer, VectorView<RDD::UniformSetID>(bind_uniform_sets_instruction->uniform_set_ids(), bind_uniform_sets_instruction->set_count), bind_uniform_sets_instruction->shader, bind_uniform_sets_instruction->first_set_index, bind_uniform_sets_instruction->set_count, bind_uniform_sets_instruction->dynamic_offsets_mask);
				instruction_data_cursor += sizeof(DrawListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * bind_uniform_sets_instruction->set_count;
			} break;
			case DrawListInstruction::TYPE_BIND_VERTEX_BUFFERS: {
				const DrawListBindVertexBuffersInstruction *bind_vertex_buffers_instruction = reinterpret_cast<const DrawListBindVertexBuffersInstruction *>(instruction);
				driver->command_render_bind_vertex_buffers(p_command_buffer, bind_vertex_buffers_instruction->vertex_buffers_count, bind_vertex_buffers_instruction->vertex_buffers(), bind_vertex_buffers_instruction->vertex_buffer_offsets(), bind_vertex_buffers_instruction->dynamic_offsets_mask);
				instruction_data_cursor += sizeof(DrawListBindVertexBuffersInstruction);
				instruction_data_cursor += sizeof(RDD::BufferID) * bind_vertex_buffers_instruction->vertex_buffers_count;
				instruction_data_cursor += sizeof(uint64_t) * bind_vertex_buffers_instruction->vertex_buffers_count;
			} break;
			case DrawListInstruction::TYPE_CLEAR_ATTACHMENTS: {
				const DrawListClearAttachmentsInstruction *clear_attachments_instruction = reinterpret_cast<const DrawListClearAttachmentsInstruction *>(instruction);
				const VectorView attachments_clear_view(clear_attachments_instruction->attachments_clear(), clear_attachments_instruction->attachments_clear_count);
				const VectorView attachments_clear_rect_view(clear_attachments_instruction->attachments_clear_rect(), clear_attachments_instruction->attachments_clear_rect_count);
				driver->command_render_clear_attachments(p_command_buffer, attachments_clear_view, attachments_clear_rect_view);
				instruction_data_cursor += sizeof(DrawListClearAttachmentsInstruction);
				instruction_data_cursor += sizeof(RDD::AttachmentClear) * clear_attachments_instruction->attachments_clear_count;
				instruction_data_cursor += sizeof(Rect2i) * clear_attachments_instruction->attachments_clear_rect_count;
			} break;
			case DrawListInstruction::TYPE_DRAW: {
				const DrawListDrawInstruction *draw_instruction = reinterpret_cast<const DrawListDrawInstruction *>(instruction);
				driver->command_render_draw(p_command_buffer, draw_instruction->vertex_count, draw_instruction->instance_count, 0, 0);
				instruction_data_cursor += sizeof(DrawListDrawInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDEXED: {
				const DrawListDrawIndexedInstruction *draw_indexed_instruction = reinterpret_cast<const DrawListDrawIndexedInstruction *>(instruction);
				driver->command_render_draw_indexed(p_command_buffer, draw_indexed_instruction->index_count, draw_indexed_instruction->instance_count, draw_indexed_instruction->first_index, 0, 0);
				instruction_data_cursor += sizeof(DrawListDrawIndexedInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDIRECT: {
				const DrawListDrawIndirectInstruction *draw_indirect_instruction = reinterpret_cast<const DrawListDrawIndirectInstruction *>(instruction);
				driver->command_render_draw_indirect(p_command_buffer, draw_indirect_instruction->buffer, draw_indirect_instruction->offset, draw_indirect_instruction->draw_count, draw_indirect_instruction->stride);
				instruction_data_cursor += sizeof(DrawListDrawIndirectInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDEXED_INDIRECT: {
				const DrawListDrawIndexedIndirectInstruction *draw_indexed_indirect_instruction = reinterpret_cast<const DrawListDrawIndexedIndirectInstruction *>(instruction);
				driver->command_render_draw_indexed_indirect(p_command_buffer, draw_indexed_indirect_instruction->buffer, draw_indexed_indirect_instruction->offset, draw_indexed_indirect_instruction->draw_count, draw_indexed_indirect_instruction->stride);
				instruction_data_cursor += sizeof(DrawListDrawIndexedIndirectInstruction);
			} break;
			case DrawListInstruction::TYPE_EXECUTE_COMMANDS: {
				const DrawListExecuteCommandsInstruction *execute_commands_instruction = reinterpret_cast<const DrawListExecuteCommandsInstruction *>(instruction);
				driver->command_buffer_execute_secondary(p_command_buffer, execute_commands_instruction->command_buffer);
				instruction_data_cursor += sizeof(DrawListExecuteCommandsInstruction);
			} break;
			case DrawListInstruction::TYPE_TIMESTAMP: {
				const auto *sample = reinterpret_cast<const DrawListTimestampInstruction *>(instruction);
				driver->command_timestamp_write(p_command_buffer, sample->pool, sample->index);
				instruction_data_cursor += sizeof(DrawListTimestampInstruction);
			} break;
			case DrawListInstruction::TYPE_NEXT_SUBPASS: {
				const DrawListNextSubpassInstruction *next_subpass_instruction = reinterpret_cast<const DrawListNextSubpassInstruction *>(instruction);
				driver->command_next_render_subpass(p_command_buffer, next_subpass_instruction->command_buffer_type);
				instruction_data_cursor += sizeof(DrawListNextSubpassInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_BLEND_CONSTANTS: {
				const DrawListSetBlendConstantsInstruction *set_blend_constants_instruction = reinterpret_cast<const DrawListSetBlendConstantsInstruction *>(instruction);
				driver->command_render_set_blend_constants(p_command_buffer, set_blend_constants_instruction->color);
				instruction_data_cursor += sizeof(DrawListSetBlendConstantsInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_LINE_WIDTH: {
				const DrawListSetLineWidthInstruction *set_line_width_instruction = reinterpret_cast<const DrawListSetLineWidthInstruction *>(instruction);
				driver->command_render_set_line_width(p_command_buffer, set_line_width_instruction->width);
				instruction_data_cursor += sizeof(DrawListSetLineWidthInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const DrawListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const DrawListSetPushConstantInstruction *>(instruction);
				const VectorView push_constant_data_view(reinterpret_cast<const uint32_t *>(set_push_constant_instruction->data()), set_push_constant_instruction->size / sizeof(uint32_t));
				driver->command_bind_push_constants(p_command_buffer, set_push_constant_instruction->shader, 0, push_constant_data_view);
				instruction_data_cursor += sizeof(DrawListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case DrawListInstruction::TYPE_SET_SCISSOR: {
				const DrawListSetScissorInstruction *set_scissor_instruction = reinterpret_cast<const DrawListSetScissorInstruction *>(instruction);
				driver->command_render_set_scissor(p_command_buffer, set_scissor_instruction->rect);
				instruction_data_cursor += sizeof(DrawListSetScissorInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_VIEWPORT: {
				const DrawListSetViewportInstruction *set_viewport_instruction = reinterpret_cast<const DrawListSetViewportInstruction *>(instruction);
				driver->command_render_set_viewport(p_command_buffer, set_viewport_instruction->rect);
				instruction_data_cursor += sizeof(DrawListSetViewportInstruction);
			} break;
			case DrawListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const DrawListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const DrawListUniformSetPrepareForUseInstruction *>(instruction);
				driver->command_uniform_set_prepare_for_use(p_command_buffer, uniform_set_prepare_for_use_instruction->uniform_set, uniform_set_prepare_for_use_instruction->shader, uniform_set_prepare_for_use_instruction->set_index);
				instruction_data_cursor += sizeof(DrawListUniformSetPrepareForUseInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown draw list instruction type.");
				return;
		}

		instruction_data_cursor = GRAPH_ALIGN(instruction_data_cursor);
	}
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::_add_draw_list_begin(FramebufferCache *p_framebuffer_cache, RDD::RenderPassID p_render_pass, RDD::FramebufferID p_framebuffer, Rect2i p_region, VectorView<AttachmentOperation> p_attachment_operations, VectorView<AttachmentOperation> p_attachment_stencil_operations, VectorView<RDD::RenderPassClearValue> p_attachment_clear_values, BitField<RDD::PipelineStageBits> p_stages, uint32_t p_breadcrumb, bool p_split_cmd_buffer) {
	DEV_ASSERT(p_attachment_operations.size() == p_attachment_clear_values.size());

	draw_instruction_list.clear();
	draw_instruction_list.index++;
	draw_instruction_list.framebuffer_cache = p_framebuffer_cache;
	draw_instruction_list.render_pass = p_render_pass;
	draw_instruction_list.framebuffer = p_framebuffer;
	draw_instruction_list.region = p_region;
	draw_instruction_list.stages = p_stages;
	draw_instruction_list.attachment_operations.resize(p_attachment_operations.size());
	draw_instruction_list.attachment_stencil_operations.resize(p_attachment_operations.size());
	draw_instruction_list.attachment_clear_values.resize(p_attachment_clear_values.size());

	const bool has_stencil_ops = p_attachment_stencil_operations.size() == p_attachment_operations.size();
	for (uint32_t i = 0; i < p_attachment_operations.size(); i++) {
		draw_instruction_list.attachment_operations[i] = p_attachment_operations[i];
		draw_instruction_list.attachment_stencil_operations[i] = has_stencil_ops ? p_attachment_stencil_operations[i] : p_attachment_operations[i];
		draw_instruction_list.attachment_clear_values[i] = p_attachment_clear_values[i];
	}

	draw_instruction_list.split_cmd_buffer = p_split_cmd_buffer;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	draw_instruction_list.breadcrumb = p_breadcrumb;
#endif
	workarounds_state.bound_any_draw_list_pipeline = false;
	return { graph_instance, uint64_t(tracking_frame), 5, uint32_t(draw_instruction_list.index), 0 };
}

void RenderingDeviceGraph::_run_secondary_command_buffer_task(const SecondaryCommandBuffer *p_secondary) {
	driver->command_buffer_begin_secondary(p_secondary->command_buffer, p_secondary->render_pass, 0, p_secondary->framebuffer);
	_run_draw_list_command(p_secondary->command_buffer, p_secondary->instruction_data.ptr(), p_secondary->instruction_data.size());
	driver->command_buffer_end(p_secondary->command_buffer);
}

void RenderingDeviceGraph::_wait_for_secondary_command_buffer_tasks() {
	for (uint32_t i = 0; i < frames[frame].secondary_command_buffers_used; i++) {
		WorkerThreadPool::TaskID &task = frames[frame].secondary_command_buffers[i].task;
		if (task != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task);
			task = WorkerThreadPool::INVALID_TASK_ID;
		}
	}
}

bool RenderingDeviceGraph::_level_is_all_compute_lists(const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count) const {
	if (p_sorted_commands_count == 0) {
		return false;
	}
	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const uint32_t command_index = p_sorted_commands[i].index;
		const RecordedCommand *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[command_index]]);
		if (command->type != RecordedCommand::TYPE_COMPUTE_LIST) {
			return false;
		}
	}
	return true;
}

bool RenderingDeviceGraph::_can_coalesce_next_compute_level(const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count) const {
	if (!_level_is_all_compute_lists(p_sorted_commands, p_sorted_commands_count)) {
		return false;
	}
	constexpr uint64_t kComputeCoalesceAllowedPrevStages =
			uint64_t(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT) |
			uint64_t(RDD::PIPELINE_STAGE_TOP_OF_PIPE_BIT) |
			uint64_t(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const uint32_t command_index = p_sorted_commands[i].index;
		const RecordedCommand *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[command_index]]);
		if (command->normalization_barrier_count > 0 || command->transition_barrier_count > 0 || command->acceleration_structure_barrier_count > 0) {
			return false;
		}
		// Vulkan has no encoder boundary synchronizing prior copy/graphics passes; if any command
		// in the next level depends on non-compute stages (e.g. TRANSFER/COPY or GRAPHICS), do not
		// drop the full pipeline barrier in favor of a compute-only memory barrier.
		if ((int64_t(command->previous_stages) & ~int64_t(kComputeCoalesceAllowedPrevStages)) != 0) {
			return false;
		}
	}
	return true;
}

bool RenderingDeviceGraph::_level_has_draw_list(const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count) const {
	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const RecordedCommand *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[p_sorted_commands[i].index]]);
		if (command->type == RecordedCommand::TYPE_DRAW_LIST) {
			return true;
		}
	}
	return false;
}

void RenderingDeviceGraph::_run_render_commands(int32_t p_level, const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count, RDD::CommandBufferID &r_command_buffer, CommandBufferPool &r_command_buffer_pool, int32_t &r_current_label_index, int32_t &r_current_label_level, bool &r_compute_pass_open, bool p_keep_compute_pass_open, bool p_skip_group_begin) {
	if (command_buffer_begun.is_empty()) {
		command_buffer_begun.push_back(primary_command_buffer_begun); // Primary begin belongs to RenderingDevice.
	}
	if (!primary_command_buffer_begun || command_buffer_begin_failed) {
		return;
	}
	if (!p_skip_group_begin) {
		driver->command_group_begin(r_command_buffer);
	}
	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const uint32_t command_index = p_sorted_commands[i].index;
		const uint32_t command_data_offset = command_data_offsets[command_index];
		const RecordedCommand *command = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offset]);
		if (i > 0 &&
				((command->type == RecordedCommand::TYPE_COMPUTE_LIST && _cb_exceeds_compute_budget()) ||
						(command->type == RecordedCommand::TYPE_DRAW_LIST && _should_split_compute_before_graphics()))) {
			// Intra-level safety net: multiple independent PrecompiledComputeLists can sit in the
			// same RDG level and accumulate internal compute barriers/dispatches past the driver cliff,
			// or precede a draw list in the same level.
			// Between commands in this loop no render pass is active and a command group is open.
			if (!_split_command_buffer(r_command_buffer, r_command_buffer_pool, r_current_label_index, r_current_label_level, r_compute_pass_open, true)) {
				return;
			}
			driver->command_group_begin(r_command_buffer);
		}
		if (r_compute_pass_open && command_label_count > 0 && (command->label_index != r_current_label_index || p_level != r_current_label_level)) {
			driver->command_end_compute_pass(r_command_buffer);
			r_compute_pass_open = false;
		}
		_run_label_command_change(r_command_buffer, command->label_index, p_level, false, true, &p_sorted_commands[i], p_sorted_commands_count - i, r_current_label_index, r_current_label_level);

		if (command->type != RecordedCommand::TYPE_COMPUTE_LIST && r_compute_pass_open) {
			driver->command_end_compute_pass(r_command_buffer);
			r_compute_pass_open = false;
		}

		switch (command->type) {
			case RecordedCommand::TYPE_BOTTOM_LEVEL_ACCELERATION_STRUCTURE_BUILD: {
				const RecordedBottomLevelAccelerationStructureBuildCommand *blas_build_command = reinterpret_cast<const RecordedBottomLevelAccelerationStructureBuildCommand *>(command);
				driver->command_build_blas(r_command_buffer, blas_build_command->acceleration_structure, blas_build_command->scratch_buffer);
			} break;
			case RecordedCommand::TYPE_TOP_LEVEL_ACCELERATION_STRUCTURE_BUILD: {
				const RecordedTopLevelAccelerationStructureBuildCommand *tlas_build_command = reinterpret_cast<const RecordedTopLevelAccelerationStructureBuildCommand *>(command);
				driver->command_build_tlas(r_command_buffer, tlas_build_command->acceleration_structure, tlas_build_command->scratch_buffer, tlas_build_command->instance_buffer, tlas_build_command->instance_offset, tlas_build_command->instance_count);
			} break;
			case RecordedCommand::TYPE_BUFFER_CLEAR: {
				const RecordedBufferClearCommand *buffer_clear_command = reinterpret_cast<const RecordedBufferClearCommand *>(command);
				if (unlikely(!buffer_clear_command->buffer.id)) {
					ERR_PRINT("RDG: Skipping TYPE_BUFFER_CLEAR with null buffer ID.");
					break;
				}
				driver->command_clear_buffer(r_command_buffer, buffer_clear_command->buffer, buffer_clear_command->offset, buffer_clear_command->size);
			} break;
			case RecordedCommand::TYPE_BUFFER_CLEAR_BATCH: {
				const RecordedBufferClearBatchCommand *batch_command = reinterpret_cast<const RecordedBufferClearBatchCommand *>(command);
				const RecordedBufferBatchClear *batch_clears = batch_command->clears();
				const uint32_t count = batch_command->clears_count;
				driver->command_clear_buffer_batch(r_command_buffer, VectorView(batch_clears, count));
			} break;
			case RecordedCommand::TYPE_BUFFER_COPY: {
				const RecordedBufferCopyCommand *buffer_copy_command = reinterpret_cast<const RecordedBufferCopyCommand *>(command);
				if (unlikely(!buffer_copy_command->source.id || !buffer_copy_command->destination.id)) {
					ERR_PRINT("RDG: Skipping TYPE_BUFFER_COPY with null buffer ID.");
					break;
				}
				driver->command_copy_buffer(r_command_buffer, buffer_copy_command->source, buffer_copy_command->destination, buffer_copy_command->region);
			} break;
			case RecordedCommand::TYPE_BUFFER_GET_DATA: {
				const RecordedBufferGetDataCommand *buffer_get_data_command = reinterpret_cast<const RecordedBufferGetDataCommand *>(command);
				if (unlikely(!buffer_get_data_command->source.id || !buffer_get_data_command->destination.id)) {
					ERR_PRINT("RDG: Skipping TYPE_BUFFER_GET_DATA with null buffer ID.");
					break;
				}
				driver->command_copy_buffer(r_command_buffer, buffer_get_data_command->source, buffer_get_data_command->destination, buffer_get_data_command->region);
				workarounds_state.cb_has_buffer_readback = true;
			} break;
			case RecordedCommand::TYPE_BUFFER_UPDATE: {
				const RecordedBufferUpdateCommand *buffer_update_command = reinterpret_cast<const RecordedBufferUpdateCommand *>(command);
				const RecordedBufferCopy *command_buffer_copies = buffer_update_command->buffer_copies();
				for (uint32_t j = 0; j < buffer_update_command->buffer_copies_count; j++) {
					if (unlikely(!command_buffer_copies[j].source.id || !buffer_update_command->destination.id)) {
						ERR_PRINT("RDG: Skipping TYPE_BUFFER_UPDATE with null buffer ID.");
						continue;
					}
					driver->command_copy_buffer(r_command_buffer, command_buffer_copies[j].source, buffer_update_command->destination, command_buffer_copies[j].region);
				}
			} break;
			case RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH:
			case RecordedCommand::TYPE_BUFFER_UPDATE_BATCH: {
				const RecordedBufferBatchCommand *batch_command = reinterpret_cast<const RecordedBufferBatchCommand *>(command);
				const RecordedBufferBatchCopy *batch_copies = batch_command->copies();
				const uint32_t count = batch_command->copies_count;
				driver->command_copy_buffer_batch(r_command_buffer, VectorView(batch_copies, count));
				if (command->type == RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH && count > 0) {
					workarounds_state.cb_has_buffer_readback = true;
				}
			} break;
			case RecordedCommand::TYPE_DRIVER_CALLBACK: {
				const RecordedDriverCallbackCommand *driver_callback_command = reinterpret_cast<const RecordedDriverCallbackCommand *>(command);
				driver_callback_command->callback(driver, r_command_buffer, driver_callback_command->userdata);
			} break;
			case RecordedCommand::TYPE_WAVE_STATUS_GATHER: {
				RecordedWaveStatusGatherCommand *gather_command = reinterpret_cast<RecordedWaveStatusGatherCommand *>(&command_data[command_data_offset]);
				RDD::WaveCompletionCallback cb = gather_command->completion_callback;
				void *ud = gather_command->completion_userdata;
				const uint64_t seq = gather_command->wave_exec_seq;
				gather_command->completion_callback = nullptr;
				gather_command->completion_userdata = nullptr;
				const bool driver_took_cb = driver->command_wave_status_gather(
						r_command_buffer,
						gather_command->dst_buffer,
						gather_command->dst_slot_byte_offset,
						seq,
						gather_command->fault_count,
						gather_command->gate_count,
						gather_command->count_count,
						VectorView<RDD::WaveStatusGatherDesc>(gather_command->gathers(), gather_command->gathers_count),
						cb,
						ud);
				if (driver_took_cb || cb != nullptr || gather_command->gathers_count > 0) {
					workarounds_state.cb_has_buffer_readback = true;
				}
				if (!driver_took_cb && cb != nullptr) {
					cb(ud, seq, false, false);
				}
			} break;
			case RecordedCommand::TYPE_RAYTRACING_LIST: {
				const RecordedRaytracingListCommand *raytracing_list_command = reinterpret_cast<const RecordedRaytracingListCommand *>(command);
				_run_raytracing_list_command(r_command_buffer, raytracing_list_command->instruction_data(), raytracing_list_command->instruction_data_size);
			} break;
			case RecordedCommand::TYPE_COMPUTE_LIST: {
				if (driver_workarounds.avoid_compute_after_draw && workarounds_state.draw_list_found) {
					if (r_compute_pass_open) {
						driver->command_end_compute_pass(r_command_buffer);
						r_compute_pass_open = false;
					}
					// Avoid compute after draw workaround. Refer to the comment that enables this in the Vulkan driver for more information.
					workarounds_state.draw_list_found = false;
					workarounds_state.cb_has_buffer_readback = false;
					workarounds_state.cb_barrier_count = 0;
					workarounds_state.cb_compute_dispatch_count = 0;

					// Create or reuse a command buffer and finish recording the current one.
					driver->command_buffer_end(r_command_buffer);

					while (r_command_buffer_pool.buffers_used >= r_command_buffer_pool.buffers.size()) {
						RDD::CommandBufferID command_buffer = driver->command_buffer_create(r_command_buffer_pool.pool);
						RDD::SemaphoreID command_semaphore = driver->semaphore_create();
						r_command_buffer_pool.buffers.push_back(command_buffer);
						r_command_buffer_pool.semaphores.push_back(command_semaphore);
					}

					// Start recording on the next usable command buffer from the pool.
					uint32_t command_buffer_index = r_command_buffer_pool.buffers_used++;
					r_command_buffer = r_command_buffer_pool.buffers[command_buffer_index];
					const bool begun = driver->command_buffer_begin(r_command_buffer);
					command_buffer_begun.push_back(begun);
					if (!begun) {
						command_buffer_begin_failed = true;
						return;
					}
				}

				if (driver_workarounds.avoid_draw_after_compute) {
					workarounds_state.compute_list_found = true;
				}

				const RecordedComputeListCommand *compute_list_command = reinterpret_cast<const RecordedComputeListCommand *>(command);
				if (!r_compute_pass_open) {
					driver->command_begin_compute_pass(r_command_buffer);
					r_compute_pass_open = true;
				}
				if (!_run_compute_list_command(r_command_buffer, r_command_buffer_pool, r_current_label_index, r_current_label_level, r_compute_pass_open, compute_list_command->instruction_data(), compute_list_command->instruction_data_size)) {
					return;
				}
			} break;
			case RecordedCommand::TYPE_DRAW_LIST: {
				if (driver_workarounds.avoid_compute_after_draw) {
					// Indicate that a draw list was encountered for the workaround.
					workarounds_state.draw_list_found = true;
				}

				const RecordedDrawListCommand *draw_list_command = reinterpret_cast<const RecordedDrawListCommand *>(command);
				bool should_split = draw_list_command->split_cmd_buffer;
				if (driver_workarounds.avoid_draw_after_compute && workarounds_state.compute_list_found) {
					workarounds_state.compute_list_found = false;
					should_split = true;
				}

				if (should_split) {
					workarounds_state.cb_has_buffer_readback = false;
					workarounds_state.cb_barrier_count = 0;
					workarounds_state.cb_compute_dispatch_count = 0;
					// Create or reuse a command buffer and finish recording the current one.
					driver->command_buffer_end(r_command_buffer);

					while (r_command_buffer_pool.buffers_used >= r_command_buffer_pool.buffers.size()) {
						RDD::CommandBufferID command_buffer = driver->command_buffer_create(r_command_buffer_pool.pool);
						RDD::SemaphoreID command_semaphore = driver->semaphore_create();
						r_command_buffer_pool.buffers.push_back(command_buffer);
						r_command_buffer_pool.semaphores.push_back(command_semaphore);
					}

					// Start recording on the next usable command buffer from the pool.
					uint32_t command_buffer_index = r_command_buffer_pool.buffers_used++;
					r_command_buffer = r_command_buffer_pool.buffers[command_buffer_index];
					const bool begun = driver->command_buffer_begin(r_command_buffer);
					command_buffer_begun.push_back(begun);
					if (!begun) {
						command_buffer_begin_failed = true;
						return;
					}
				}

				const VectorView clear_values(draw_list_command->clear_values(), draw_list_command->clear_values_count);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
				driver->command_insert_breadcrumb(r_command_buffer, draw_list_command->breadcrumb);
#endif
				RDD::RenderPassID render_pass;
				RDD::FramebufferID framebuffer;
				if (draw_list_command->framebuffer_cache != nullptr) {
					_get_draw_list_render_pass_and_framebuffer(draw_list_command, render_pass, framebuffer);
				} else {
					render_pass = draw_list_command->render_pass;
					framebuffer = draw_list_command->framebuffer;
				}

				if (framebuffer && render_pass) {
					driver->command_begin_render_pass(r_command_buffer, render_pass, framebuffer, draw_list_command->command_buffer_type, draw_list_command->region, clear_values);
					_run_draw_list_command(r_command_buffer, draw_list_command->instruction_data(), draw_list_command->instruction_data_size);
					driver->command_end_render_pass(r_command_buffer);
				} else {
					// A skipped render pass has no executed draw instruction mapping.
					continue;
				}
			} break;
			case RecordedCommand::TYPE_TEXTURE_CLEAR_COLOR: {
				const RecordedTextureClearColorCommand *texture_clear_color_command = reinterpret_cast<const RecordedTextureClearColorCommand *>(command);
				driver->command_clear_color_texture(r_command_buffer, texture_clear_color_command->texture, RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL, texture_clear_color_command->color, texture_clear_color_command->range);
			} break;
			case RecordedCommand::TYPE_TEXTURE_CLEAR_DEPTH_STENCIL: {
				const RecordedTextureClearDepthStencilCommand *texture_clear_depth_stencil_command = reinterpret_cast<const RecordedTextureClearDepthStencilCommand *>(command);
				driver->command_clear_depth_stencil_texture(r_command_buffer, texture_clear_depth_stencil_command->texture, RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL, texture_clear_depth_stencil_command->depth, texture_clear_depth_stencil_command->stencil, texture_clear_depth_stencil_command->range);
			} break;
			case RecordedCommand::TYPE_TEXTURE_COPY: {
				const RecordedTextureCopyCommand *texture_copy_command = reinterpret_cast<const RecordedTextureCopyCommand *>(command);
				const VectorView<RDD::TextureCopyRegion> command_texture_copy_regions_view(texture_copy_command->texture_copy_regions(), texture_copy_command->texture_copy_regions_count);
				driver->command_copy_texture(r_command_buffer, texture_copy_command->from_texture, RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL, texture_copy_command->to_texture, RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL, command_texture_copy_regions_view);
			} break;
			case RecordedCommand::TYPE_TEXTURE_GET_DATA: {
				const RecordedTextureGetDataCommand *texture_get_data_command = reinterpret_cast<const RecordedTextureGetDataCommand *>(command);
				const VectorView<RDD::BufferTextureCopyRegion> command_buffer_texture_copy_regions_view(texture_get_data_command->buffer_texture_copy_regions(), texture_get_data_command->buffer_texture_copy_regions_count);
				driver->command_copy_texture_to_buffer(r_command_buffer, texture_get_data_command->from_texture, RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL, texture_get_data_command->to_buffer, command_buffer_texture_copy_regions_view);
			} break;
			case RecordedCommand::TYPE_TEXTURE_RESOLVE: {
				const RecordedTextureResolveCommand *texture_resolve_command = reinterpret_cast<const RecordedTextureResolveCommand *>(command);
				driver->command_resolve_texture(r_command_buffer, texture_resolve_command->from_texture, RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL, texture_resolve_command->src_layer, texture_resolve_command->src_mipmap, texture_resolve_command->to_texture, RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL, texture_resolve_command->dst_layer, texture_resolve_command->dst_mipmap);
			} break;
			case RecordedCommand::TYPE_TEXTURE_UPDATE: {
				const RecordedTextureUpdateCommand *texture_update_command = reinterpret_cast<const RecordedTextureUpdateCommand *>(command);
				const RecordedBufferToTextureCopy *command_buffer_to_texture_copies = texture_update_command->buffer_to_texture_copies();
				for (uint32_t j = 0; j < texture_update_command->buffer_to_texture_copies_count; j++) {
					driver->command_copy_buffer_to_texture(r_command_buffer, command_buffer_to_texture_copies[j].from_buffer, texture_update_command->to_texture, RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL, command_buffer_to_texture_copies[j].region);
				}
			} break;
			case RecordedCommand::TYPE_CAPTURE_TIMESTAMP: {
				const RecordedCaptureTimestampCommand *texture_capture_timestamp_command = reinterpret_cast<const RecordedCaptureTimestampCommand *>(command);
				driver->command_timestamp_write(r_command_buffer, texture_capture_timestamp_command->pool, texture_capture_timestamp_command->index);
			} break;
			default: {
				DEV_ASSERT(false && "Unknown recorded command type.");
				return;
			}
		}
		const uint32_t slot = r_command_buffer_pool.buffers_used;
		while (command_buffer_ids.size() <= slot) {
			command_buffer_ids.push_back(RDD::CommandBufferID());
		}
		command_buffer_slots[command_index] = slot;
		command_buffer_ids[slot] = r_command_buffer;
	}
	if (r_compute_pass_open && !p_keep_compute_pass_open) {
		driver->command_end_compute_pass(r_command_buffer);
		r_compute_pass_open = false;
	}
	if (!p_keep_compute_pass_open) {
		driver->command_group_end(r_command_buffer);
	}
}

bool RenderingDeviceGraph::_split_command_buffer(RDD::CommandBufferID &r_command_buffer, CommandBufferPool &r_command_buffer_pool, int32_t &r_current_label_index, int32_t &r_current_label_level, bool &r_compute_pass_open, bool p_close_command_group) {
	if (r_compute_pass_open) {
		driver->command_end_compute_pass(r_command_buffer);
		r_compute_pass_open = false;
	}
	if (p_close_command_group) {
		driver->command_group_end(r_command_buffer);
	}
	if (command_label_count > 0) {
		driver->command_end_label(r_command_buffer);
		r_current_label_index = -1;
		r_current_label_level = -1;
	}

	workarounds_state.draw_list_found = false;
	workarounds_state.cb_has_buffer_readback = false;
	workarounds_state.cb_barrier_count = 0;
	workarounds_state.cb_compute_dispatch_count = 0;

	driver->command_buffer_end(r_command_buffer);

	while (r_command_buffer_pool.buffers_used >= r_command_buffer_pool.buffers.size()) {
		RDD::CommandBufferID command_buffer = driver->command_buffer_create(r_command_buffer_pool.pool);
		RDD::SemaphoreID command_semaphore = driver->semaphore_create();
		r_command_buffer_pool.buffers.push_back(command_buffer);
		r_command_buffer_pool.semaphores.push_back(command_semaphore);
	}

	uint32_t command_buffer_index = r_command_buffer_pool.buffers_used++;
	r_command_buffer = r_command_buffer_pool.buffers[command_buffer_index];
	const bool begun = driver->command_buffer_begin(r_command_buffer);
	command_buffer_begun.push_back(begun);
	if (!begun) {
		command_buffer_begin_failed = true;
		return false;
	}
	if (command_label_count > 0) {
		_run_label_command_change(r_command_buffer, -1, -1, true, true, nullptr, 0, r_current_label_index, r_current_label_level);
	}
	return true;
}

void RenderingDeviceGraph::_run_label_command_change(RDD::CommandBufferID p_command_buffer, int32_t p_new_label_index, int32_t p_new_level, bool p_ignore_previous_value, bool p_use_label_for_empty, const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count, int32_t &r_current_label_index, int32_t &r_current_label_level) {
	if (command_label_count == 0) {
		// Ignore any label operations if no labels were pushed.
		return;
	}

	if (p_ignore_previous_value || p_new_label_index != r_current_label_index || p_new_level != r_current_label_level) {
		if (!p_ignore_previous_value && (p_use_label_for_empty || r_current_label_index >= 0 || r_current_label_level >= 0)) {
			// End the current label.
			driver->command_end_label(p_command_buffer);
		}

		String label_name;
		Color label_color;
		if (p_new_label_index >= 0) {
			const char *label_chars = &command_label_chars[command_label_offsets[p_new_label_index]];
			label_name.append_utf8(label_chars);
			label_color = command_label_colors[p_new_label_index];
		} else if (p_use_label_for_empty) {
			label_name = "Command Graph";
			label_color = Color(1, 1, 1, 1);
		} else {
			return;
		}

		// Add the level to the name.
		label_name += " (L" + itos(p_new_level) + ")";

		if (p_sorted_commands != nullptr && p_sorted_commands_count > 0) {
			// Analyze the commands in the level that have the same label to detect what type of operations are performed.
			bool copy_commands = false;
			bool compute_commands = false;
			bool draw_commands = false;
			bool custom_commands = false;
			for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
				const uint32_t command_index = p_sorted_commands[i].index;
				const uint32_t command_data_offset = command_data_offsets[command_index];
				const RecordedCommand *command = reinterpret_cast<RecordedCommand *>(&command_data[command_data_offset]);
				if (command->label_index != p_new_label_index) {
					break;
				}

				switch (command->type) {
					case RecordedCommand::TYPE_BUFFER_CLEAR:
					case RecordedCommand::TYPE_BUFFER_CLEAR_BATCH:
					case RecordedCommand::TYPE_BUFFER_COPY:
					case RecordedCommand::TYPE_BUFFER_GET_DATA:
					case RecordedCommand::TYPE_BUFFER_UPDATE:
					case RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH:
					case RecordedCommand::TYPE_BUFFER_UPDATE_BATCH:
					case RecordedCommand::TYPE_WAVE_STATUS_GATHER:
					case RecordedCommand::TYPE_TEXTURE_CLEAR_COLOR:
					case RecordedCommand::TYPE_TEXTURE_CLEAR_DEPTH_STENCIL:
					case RecordedCommand::TYPE_TEXTURE_COPY:
					case RecordedCommand::TYPE_TEXTURE_GET_DATA:
					case RecordedCommand::TYPE_TEXTURE_RESOLVE:
					case RecordedCommand::TYPE_TEXTURE_UPDATE: {
						copy_commands = true;
					} break;
					case RecordedCommand::TYPE_COMPUTE_LIST: {
						compute_commands = true;
					} break;
					case RecordedCommand::TYPE_DRAW_LIST: {
						draw_commands = true;
					} break;
					case RecordedCommand::TYPE_DRIVER_CALLBACK: {
						custom_commands = true;
					} break;
					default: {
						// Ignore command.
					} break;
				}

				if (copy_commands && compute_commands && draw_commands && custom_commands) {
					// There's no more command types to find.
					break;
				}
			}

			if (copy_commands || compute_commands || draw_commands || custom_commands) {
				// Add the operations to the name.
				bool plus_after_copy = copy_commands && (compute_commands || draw_commands || custom_commands);
				bool plus_after_compute = compute_commands && (draw_commands || custom_commands);
				bool plus_after_draw = draw_commands && custom_commands;
				label_name += " (";
				label_name += copy_commands ? "Copy" : "";
				label_name += plus_after_copy ? "+" : "";
				label_name += compute_commands ? "Compute" : "";
				label_name += plus_after_compute ? "+" : "";
				label_name += draw_commands ? "Draw" : "";
				label_name += plus_after_draw ? "+" : "";
				label_name += custom_commands ? "Custom" : "";
				label_name += ")";
			}
		}

		// Start the new label.
		CharString label_name_utf8 = label_name.utf8();
		driver->command_begin_label(p_command_buffer, label_name_utf8.get_data(), label_color);

		r_current_label_index = p_new_label_index;
		r_current_label_level = p_new_level;
	}
}

void RenderingDeviceGraph::_boost_priority_for_render_commands(RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count, uint32_t &r_boosted_priority) {
	if (p_sorted_commands_count == 0) {
		return;
	}

	const uint32_t boosted_priority_value = 0;
	if (r_boosted_priority > 0) {
		bool perform_sort = false;
		for (uint32_t j = 0; j < p_sorted_commands_count; j++) {
			if (p_sorted_commands[j].priority == r_boosted_priority) {
				p_sorted_commands[j].priority = boosted_priority_value;
				perform_sort = true;
			}
		}

		if (perform_sort) {
			SortArray<RecordedCommandSort> command_sorter;
			command_sorter.sort(p_sorted_commands, p_sorted_commands_count);
		}
	}

	if (p_sorted_commands[p_sorted_commands_count - 1].priority != boosted_priority_value) {
		r_boosted_priority = p_sorted_commands[p_sorted_commands_count - 1].priority;
	}
}

void RenderingDeviceGraph::_group_barriers_for_render_commands(RDD::CommandBufferID p_command_buffer, const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count, bool p_full_memory_barrier) {
	if (!driver_honors_barriers || driver_uses_level_fences) {
		return;
	}

	barrier_group.clear();
	barrier_group.src_stages = RDD::PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	barrier_group.dst_stages = RDD::PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const uint32_t command_index = p_sorted_commands[i].index;
		const uint32_t command_data_offset = command_data_offsets[command_index];
		const RecordedCommand *command = reinterpret_cast<RecordedCommand *>(&command_data[command_data_offset]);

#if PRINT_COMMAND_RECORDING
		print_line(vformat("Grouping barriers for #%d", command_index));
#endif

		// Merge command's stage bits with the barrier group.
		barrier_group.src_stages = barrier_group.src_stages | command->previous_stages;
		barrier_group.dst_stages = barrier_group.dst_stages | command->next_stages;

		// Merge command's memory barrier bits with the barrier group.
		barrier_group.memory_barrier.src_access = barrier_group.memory_barrier.src_access | command->memory_barrier.src_access;
		barrier_group.memory_barrier.dst_access = barrier_group.memory_barrier.dst_access | command->memory_barrier.dst_access;

		// Gather texture barriers.
		for (int32_t j = 0; j < command->normalization_barrier_count; j++) {
			const RDD::TextureBarrier &recorded_barrier = command_normalization_barriers[command->normalization_barrier_index + j];
			barrier_group.normalization_barriers.push_back(recorded_barrier);
#if PRINT_COMMAND_RECORDING
			print_line(vformat("Normalization Barrier #%d", barrier_group.normalization_barriers.size() - 1));
#endif
		}

		for (int32_t j = 0; j < command->transition_barrier_count; j++) {
			const RDD::TextureBarrier &recorded_barrier = command_transition_barriers[command->transition_barrier_index + j];
			barrier_group.transition_barriers.push_back(recorded_barrier);
#if PRINT_COMMAND_RECORDING
			print_line(vformat("Transition Barrier #%d", barrier_group.transition_barriers.size() - 1));
#endif
		}

#if USE_BUFFER_BARRIERS
		// Gather buffer barriers.
		for (int32_t j = 0; j < command->buffer_barrier_count; j++) {
			const RDD::BufferBarrier &recorded_barrier = command_buffer_barriers[command->buffer_barrier_index + j];
			barrier_group.buffer_barriers.push_back(recorded_barrier);
		}
#endif

		// Gather acceleration structure barriers.
		for (int32_t j = 0; j < command->acceleration_structure_barrier_count; j++) {
			const RDD::AccelerationStructureBarrier &recorded_barrier = command_acceleration_structure_barriers[command->acceleration_structure_barrier_index + j];
			barrier_group.acceleration_structure_barriers.push_back(recorded_barrier);
		}
	}

	if (p_full_memory_barrier) {
		barrier_group.src_stages = RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT;
		barrier_group.dst_stages = RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT;
		barrier_group.memory_barrier.src_access = RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT;
		barrier_group.memory_barrier.dst_access = RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT;
	}

	const bool is_memory_barrier_empty = barrier_group.memory_barrier.src_access.is_empty() && barrier_group.memory_barrier.dst_access.is_empty();
	const bool are_texture_barriers_empty = barrier_group.normalization_barriers.is_empty() && barrier_group.transition_barriers.is_empty();
#if USE_BUFFER_BARRIERS
	const bool are_buffer_barriers_empty = barrier_group.buffer_barriers.is_empty();
#else
	const bool are_buffer_barriers_empty = true;
#endif
	const bool are_acceleration_structure_barriers_empty = barrier_group.acceleration_structure_barriers.is_empty();
	if (is_memory_barrier_empty && are_texture_barriers_empty && are_buffer_barriers_empty && are_acceleration_structure_barriers_empty) {
		// Commands don't require synchronization.
		return;
	}

	const VectorView<RDD::MemoryAccessBarrier> memory_barriers = !is_memory_barrier_empty ? barrier_group.memory_barrier : VectorView<RDD::MemoryAccessBarrier>();
	const VectorView<RDD::TextureBarrier> texture_barriers = barrier_group.normalization_barriers.is_empty() ? barrier_group.transition_barriers : barrier_group.normalization_barriers;
#if USE_BUFFER_BARRIERS
	const VectorView<RDD::BufferBarrier> buffer_barriers = !are_buffer_barriers_empty ? barrier_group.buffer_barriers : VectorView<RDD::BufferBarrier>();
#else
	const VectorView<RDD::BufferBarrier> buffer_barriers = VectorView<RDD::BufferBarrier>();
#endif
	const VectorView<RDD::AccelerationStructureBarrier> acceleration_structure_barriers = !are_acceleration_structure_barriers_empty ? barrier_group.acceleration_structure_barriers : VectorView<RDD::AccelerationStructureBarrier>();

	driver->command_pipeline_barrier(p_command_buffer, barrier_group.src_stages, barrier_group.dst_stages, memory_barriers, buffer_barriers, texture_barriers, acceleration_structure_barriers);
	++workarounds_state.cb_barrier_count;

	bool separate_texture_barriers = !barrier_group.normalization_barriers.is_empty() && !barrier_group.transition_barriers.is_empty();
	if (separate_texture_barriers) {
		driver->command_pipeline_barrier(p_command_buffer, barrier_group.src_stages, barrier_group.dst_stages, VectorView<RDD::MemoryAccessBarrier>(), VectorView<RDD::BufferBarrier>(), barrier_group.transition_barriers, VectorView<RDD::AccelerationStructureBarrier>());
		++workarounds_state.cb_barrier_count;
	}
}

void RenderingDeviceGraph::_print_render_commands(const RecordedCommandSort *p_sorted_commands, uint32_t p_sorted_commands_count) {
	for (uint32_t i = 0; i < p_sorted_commands_count; i++) {
		const uint32_t command_index = p_sorted_commands[i].index;
		const uint32_t command_level = p_sorted_commands[i].level;
		const uint32_t command_data_offset = command_data_offsets[command_index];
		const RecordedCommand *command = reinterpret_cast<RecordedCommand *>(&command_data[command_data_offset]);
		switch (command->type) {
			case RecordedCommand::TYPE_BUFFER_CLEAR: {
				const RecordedBufferClearCommand *buffer_clear_command = reinterpret_cast<const RecordedBufferClearCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER CLEAR DESTINATION", itos(buffer_clear_command->buffer.id));
			} break;
			case RecordedCommand::TYPE_BUFFER_CLEAR_BATCH: {
				const RecordedBufferClearBatchCommand *batch_command = reinterpret_cast<const RecordedBufferClearBatchCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER CLEAR BATCH CLEARS", batch_command->clears_count);
			} break;
			case RecordedCommand::TYPE_BUFFER_COPY: {
				const RecordedBufferCopyCommand *buffer_copy_command = reinterpret_cast<const RecordedBufferCopyCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER COPY SOURCE", itos(buffer_copy_command->source.id), "DESTINATION", itos(buffer_copy_command->destination.id));
			} break;
			case RecordedCommand::TYPE_BUFFER_GET_DATA: {
				const RecordedBufferGetDataCommand *buffer_get_data_command = reinterpret_cast<const RecordedBufferGetDataCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER GET DATA DESTINATION", itos(buffer_get_data_command->destination.id));
			} break;
			case RecordedCommand::TYPE_BUFFER_UPDATE: {
				const RecordedBufferUpdateCommand *buffer_update_command = reinterpret_cast<const RecordedBufferUpdateCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER UPDATE DESTINATION", itos(buffer_update_command->destination.id), "COPIES", buffer_update_command->buffer_copies_count);
			} break;
			case RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH: {
				const RecordedBufferBatchCommand *batch_command = reinterpret_cast<const RecordedBufferBatchCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER GET DATA BATCH COPIES", batch_command->copies_count);
			} break;
			case RecordedCommand::TYPE_BUFFER_UPDATE_BATCH: {
				const RecordedBufferBatchCommand *batch_command = reinterpret_cast<const RecordedBufferBatchCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "BUFFER UPDATE BATCH COPIES", batch_command->copies_count);
			} break;
			case RecordedCommand::TYPE_DRIVER_CALLBACK: {
				print_line(command_index, "LEVEL", command_level, "DRIVER CALLBACK");
			} break;
			case RecordedCommand::TYPE_WAVE_STATUS_GATHER: {
				const RecordedWaveStatusGatherCommand *gather_command = reinterpret_cast<const RecordedWaveStatusGatherCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "WAVE STATUS GATHER ITEMS", gather_command->gathers_count);
			} break;
			case RecordedCommand::TYPE_COMPUTE_LIST: {
				const RecordedComputeListCommand *compute_list_command = reinterpret_cast<const RecordedComputeListCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "COMPUTE LIST SIZE", compute_list_command->instruction_data_size);
			} break;
			case RecordedCommand::TYPE_DRAW_LIST: {
				const RecordedDrawListCommand *draw_list_command = reinterpret_cast<const RecordedDrawListCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "DRAW LIST SIZE", draw_list_command->instruction_data_size);
			} break;
			case RecordedCommand::TYPE_TEXTURE_CLEAR_COLOR: {
				const RecordedTextureClearColorCommand *texture_clear_color_command = reinterpret_cast<const RecordedTextureClearColorCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "TEXTURE CLEAR COLOR", itos(texture_clear_color_command->texture.id), "COLOR", texture_clear_color_command->color);
			} break;
			case RecordedCommand::TYPE_TEXTURE_CLEAR_DEPTH_STENCIL: {
				const RecordedTextureClearDepthStencilCommand *texture_clear_depth_stencil_command = reinterpret_cast<const RecordedTextureClearDepthStencilCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "TEXTURE CLEAR DEPTH STENCIL", itos(texture_clear_depth_stencil_command->texture.id), "DEPTH", rtos(texture_clear_depth_stencil_command->depth), "STENCIL", itos(texture_clear_depth_stencil_command->stencil));
			} break;
			case RecordedCommand::TYPE_TEXTURE_COPY: {
				const RecordedTextureCopyCommand *texture_copy_command = reinterpret_cast<const RecordedTextureCopyCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "TEXTURE COPY FROM", itos(texture_copy_command->from_texture.id), "TO", itos(texture_copy_command->to_texture.id));
			} break;
			case RecordedCommand::TYPE_TEXTURE_GET_DATA: {
				print_line(command_index, "LEVEL", command_level, "TEXTURE GET DATA");
			} break;
			case RecordedCommand::TYPE_TEXTURE_RESOLVE: {
				const RecordedTextureResolveCommand *texture_resolve_command = reinterpret_cast<const RecordedTextureResolveCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "TEXTURE RESOLVE FROM", itos(texture_resolve_command->from_texture.id), "TO", itos(texture_resolve_command->to_texture.id));
			} break;
			case RecordedCommand::TYPE_TEXTURE_UPDATE: {
				const RecordedTextureUpdateCommand *texture_update_command = reinterpret_cast<const RecordedTextureUpdateCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "TEXTURE UPDATE TO", itos(texture_update_command->to_texture.id));
			} break;
			case RecordedCommand::TYPE_CAPTURE_TIMESTAMP: {
				const RecordedCaptureTimestampCommand *texture_capture_timestamp_command = reinterpret_cast<const RecordedCaptureTimestampCommand *>(command);
				print_line(command_index, "LEVEL", command_level, "CAPTURE TIMESTAMP POOL", itos(texture_capture_timestamp_command->pool.id), "INDEX", texture_capture_timestamp_command->index);
			} break;
			default:
				DEV_ASSERT(false && "Unknown recorded command type.");
				return;
		}
	}
}

void RenderingDeviceGraph::_print_draw_list(const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(DrawListInstruction)) <= p_instruction_data_size);

		const DrawListInstruction *instruction = reinterpret_cast<const DrawListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case DrawListInstruction::TYPE_BIND_INDEX_BUFFER: {
				const DrawListBindIndexBufferInstruction *bind_index_buffer_instruction = reinterpret_cast<const DrawListBindIndexBufferInstruction *>(instruction);
				print_line("\tBIND INDEX BUFFER ID", itos(bind_index_buffer_instruction->buffer.id), "FORMAT", bind_index_buffer_instruction->format, "OFFSET", bind_index_buffer_instruction->offset);
				instruction_data_cursor += sizeof(DrawListBindIndexBufferInstruction);
			} break;
			case DrawListInstruction::TYPE_BIND_PIPELINE: {
				const DrawListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const DrawListBindPipelineInstruction *>(instruction);
				print_line("\tBIND PIPELINE ID", itos(bind_pipeline_instruction->pipeline.id));
				instruction_data_cursor += sizeof(DrawListBindPipelineInstruction);
			} break;
			case DrawListInstruction::TYPE_BIND_UNIFORM_SETS: {
				const DrawListBindUniformSetsInstruction *bind_uniform_sets_instruction = reinterpret_cast<const DrawListBindUniformSetsInstruction *>(instruction);
				print_line("\tBIND UNIFORM SETS COUNT", bind_uniform_sets_instruction->set_count);
				for (uint32_t i = 0; i < bind_uniform_sets_instruction->set_count; i++) {
					print_line("\tBIND UNIFORM SET ID", itos(bind_uniform_sets_instruction->uniform_set_ids()[i].id), "START INDEX", bind_uniform_sets_instruction->first_set_index, "DYNAMIC_OFFSETS", bind_uniform_sets_instruction->dynamic_offsets_mask);
				}
				instruction_data_cursor += sizeof(DrawListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * bind_uniform_sets_instruction->set_count;
			} break;
			case DrawListInstruction::TYPE_BIND_VERTEX_BUFFERS: {
				const DrawListBindVertexBuffersInstruction *bind_vertex_buffers_instruction = reinterpret_cast<const DrawListBindVertexBuffersInstruction *>(instruction);
				print_line("\tBIND VERTEX BUFFERS COUNT", bind_vertex_buffers_instruction->vertex_buffers_count);
				instruction_data_cursor += sizeof(DrawListBindVertexBuffersInstruction);
				instruction_data_cursor += sizeof(RDD::BufferID) * bind_vertex_buffers_instruction->vertex_buffers_count;
				instruction_data_cursor += sizeof(uint64_t) * bind_vertex_buffers_instruction->vertex_buffers_count;
			} break;
			case DrawListInstruction::TYPE_CLEAR_ATTACHMENTS: {
				const DrawListClearAttachmentsInstruction *clear_attachments_instruction = reinterpret_cast<const DrawListClearAttachmentsInstruction *>(instruction);
				print_line("\tATTACHMENTS CLEAR COUNT", clear_attachments_instruction->attachments_clear_count, "RECT COUNT", clear_attachments_instruction->attachments_clear_rect_count);
				instruction_data_cursor += sizeof(DrawListClearAttachmentsInstruction);
				instruction_data_cursor += sizeof(RDD::AttachmentClear) * clear_attachments_instruction->attachments_clear_count;
				instruction_data_cursor += sizeof(Rect2i) * clear_attachments_instruction->attachments_clear_rect_count;
			} break;
			case DrawListInstruction::TYPE_DRAW: {
				const DrawListDrawInstruction *draw_instruction = reinterpret_cast<const DrawListDrawInstruction *>(instruction);
				print_line("\tDRAW VERTICES", draw_instruction->vertex_count, "INSTANCES", draw_instruction->instance_count);
				instruction_data_cursor += sizeof(DrawListDrawInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDEXED: {
				const DrawListDrawIndexedInstruction *draw_indexed_instruction = reinterpret_cast<const DrawListDrawIndexedInstruction *>(instruction);
				print_line("\tDRAW INDICES", draw_indexed_instruction->index_count, "INSTANCES", draw_indexed_instruction->instance_count, "FIRST INDEX", draw_indexed_instruction->first_index);
				instruction_data_cursor += sizeof(DrawListDrawIndexedInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDIRECT: {
				const DrawListDrawIndirectInstruction *draw_indirect_instruction = reinterpret_cast<const DrawListDrawIndirectInstruction *>(instruction);
				print_line("\tDRAW INDIRECT BUFFER ID", itos(draw_indirect_instruction->buffer.id), "OFFSET", draw_indirect_instruction->offset, "DRAW COUNT", draw_indirect_instruction->draw_count, "STRIDE", draw_indirect_instruction->stride);
				instruction_data_cursor += sizeof(DrawListDrawIndirectInstruction);
			} break;
			case DrawListInstruction::TYPE_DRAW_INDEXED_INDIRECT: {
				const DrawListDrawIndexedIndirectInstruction *draw_indexed_indirect_instruction = reinterpret_cast<const DrawListDrawIndexedIndirectInstruction *>(instruction);
				print_line("\tDRAW INDEXED INDIRECT BUFFER ID", itos(draw_indexed_indirect_instruction->buffer.id), "OFFSET", draw_indexed_indirect_instruction->offset, "DRAW COUNT", draw_indexed_indirect_instruction->draw_count, "STRIDE", draw_indexed_indirect_instruction->stride);
				instruction_data_cursor += sizeof(DrawListDrawIndexedIndirectInstruction);
			} break;
			case DrawListInstruction::TYPE_EXECUTE_COMMANDS: {
				print_line("\tEXECUTE COMMANDS");
				instruction_data_cursor += sizeof(DrawListExecuteCommandsInstruction);
			} break;
			case DrawListInstruction::TYPE_TIMESTAMP: {
				print_line("\tTIMESTAMP");
				instruction_data_cursor += sizeof(DrawListTimestampInstruction);
			} break;
			case DrawListInstruction::TYPE_NEXT_SUBPASS: {
				print_line("\tNEXT SUBPASS");
				instruction_data_cursor += sizeof(DrawListNextSubpassInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_BLEND_CONSTANTS: {
				const DrawListSetBlendConstantsInstruction *set_blend_constants_instruction = reinterpret_cast<const DrawListSetBlendConstantsInstruction *>(instruction);
				print_line("\tSET BLEND CONSTANTS COLOR", set_blend_constants_instruction->color);
				instruction_data_cursor += sizeof(DrawListSetBlendConstantsInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_LINE_WIDTH: {
				const DrawListSetLineWidthInstruction *set_line_width_instruction = reinterpret_cast<const DrawListSetLineWidthInstruction *>(instruction);
				print_line("\tSET LINE WIDTH", set_line_width_instruction->width);
				instruction_data_cursor += sizeof(DrawListSetLineWidthInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const DrawListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const DrawListSetPushConstantInstruction *>(instruction);
				print_line("\tSET PUSH CONSTANT SIZE", set_push_constant_instruction->size);
				instruction_data_cursor += sizeof(DrawListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case DrawListInstruction::TYPE_SET_SCISSOR: {
				const DrawListSetScissorInstruction *set_scissor_instruction = reinterpret_cast<const DrawListSetScissorInstruction *>(instruction);
				print_line("\tSET SCISSOR", set_scissor_instruction->rect);
				instruction_data_cursor += sizeof(DrawListSetScissorInstruction);
			} break;
			case DrawListInstruction::TYPE_SET_VIEWPORT: {
				const DrawListSetViewportInstruction *set_viewport_instruction = reinterpret_cast<const DrawListSetViewportInstruction *>(instruction);
				print_line("\tSET VIEWPORT", set_viewport_instruction->rect);
				instruction_data_cursor += sizeof(DrawListSetViewportInstruction);
			} break;
			case DrawListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const DrawListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const DrawListUniformSetPrepareForUseInstruction *>(instruction);
				print_line("\tUNIFORM SET PREPARE FOR USE ID", itos(uniform_set_prepare_for_use_instruction->uniform_set.id), "SHADER ID", itos(uniform_set_prepare_for_use_instruction->shader.id), "INDEX", uniform_set_prepare_for_use_instruction->set_index);
				instruction_data_cursor += sizeof(DrawListUniformSetPrepareForUseInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown draw list instruction type.");
				return;
		}

		instruction_data_cursor = GRAPH_ALIGN(instruction_data_cursor);
	}
}

void RenderingDeviceGraph::_print_raytracing_list(const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(RaytracingListInstruction)) <= p_instruction_data_size);

		const RaytracingListInstruction *instruction = reinterpret_cast<const RaytracingListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case RaytracingListInstruction::TYPE_BIND_PIPELINE: {
				const RaytracingListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const RaytracingListBindPipelineInstruction *>(instruction);
				print_line("\tBIND PIPELINE ID", itos(bind_pipeline_instruction->pipeline.id));
				instruction_data_cursor += sizeof(RaytracingListBindPipelineInstruction);
			} break;
			case RaytracingListInstruction::TYPE_BIND_UNIFORM_SET: {
				const RaytracingListBindUniformSetInstruction *bind_uniform_set_instruction = reinterpret_cast<const RaytracingListBindUniformSetInstruction *>(instruction);
				print_line("\tBIND UNIFORM SET ID", itos(bind_uniform_set_instruction->uniform_set.id), "SHADER ID", itos(bind_uniform_set_instruction->shader.id));
				instruction_data_cursor += sizeof(RaytracingListBindUniformSetInstruction);
			} break;
			case RaytracingListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const RaytracingListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const RaytracingListSetPushConstantInstruction *>(instruction);
				print_line("\tSET PUSH CONSTANT SIZE", set_push_constant_instruction->size);
				instruction_data_cursor += sizeof(RaytracingListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case RaytracingListInstruction::TYPE_TRACE_RAYS: {
				const RaytracingListTraceRaysInstruction *trace_rays_instruction = reinterpret_cast<const RaytracingListTraceRaysInstruction *>(instruction);
				print_line("\tTRACE RAYS WIDTH", itos(trace_rays_instruction->width), "HEIGHT", itos(trace_rays_instruction->height));
				instruction_data_cursor += sizeof(RaytracingListTraceRaysInstruction);
			} break;
			case RaytracingListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const RaytracingListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const RaytracingListUniformSetPrepareForUseInstruction *>(instruction);
				print_line("\tUNIFORM SET PREPARE FOR USE ID", itos(uniform_set_prepare_for_use_instruction->uniform_set.id), "SHADER ID", itos(uniform_set_prepare_for_use_instruction->shader.id), "INDEX", itos(uniform_set_prepare_for_use_instruction->set_index));
				instruction_data_cursor += sizeof(RaytracingListUniformSetPrepareForUseInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown raytracing list instruction type.");
				return;
		}
	}
}

void RenderingDeviceGraph::_print_compute_list(const uint8_t *p_instruction_data, uint32_t p_instruction_data_size) {
	uint32_t instruction_data_cursor = 0;
	while (instruction_data_cursor < p_instruction_data_size) {
		DEV_ASSERT((instruction_data_cursor + sizeof(ComputeListInstruction)) <= p_instruction_data_size);

		const ComputeListInstruction *instruction = reinterpret_cast<const ComputeListInstruction *>(&p_instruction_data[instruction_data_cursor]);
		switch (instruction->type) {
			case ComputeListInstruction::TYPE_BIND_PIPELINE: {
				const ComputeListBindPipelineInstruction *bind_pipeline_instruction = reinterpret_cast<const ComputeListBindPipelineInstruction *>(instruction);
				print_line("\tBIND PIPELINE ID", itos(bind_pipeline_instruction->pipeline.id));
				instruction_data_cursor += sizeof(ComputeListBindPipelineInstruction);
			} break;
			case ComputeListInstruction::TYPE_BIND_UNIFORM_SETS: {
				const ComputeListBindUniformSetsInstruction *bind_uniform_sets_instruction = reinterpret_cast<const ComputeListBindUniformSetsInstruction *>(instruction);
				print_line("\tBIND UNIFORM SETS COUNT", bind_uniform_sets_instruction->set_count);
				for (uint32_t i = 0; i < bind_uniform_sets_instruction->set_count; i++) {
					print_line("\tBIND UNIFORM SET ID", itos(bind_uniform_sets_instruction->uniform_set_ids()[i].id), "START INDEX", bind_uniform_sets_instruction->first_set_index, "DYNAMIC_OFFSETS", bind_uniform_sets_instruction->dynamic_offsets_mask);
				}
				instruction_data_cursor += sizeof(ComputeListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * bind_uniform_sets_instruction->set_count;
			} break;
			case ComputeListInstruction::TYPE_DISPATCH: {
				const ComputeListDispatchInstruction *dispatch_instruction = reinterpret_cast<const ComputeListDispatchInstruction *>(instruction);
				print_line("\tDISPATCH", dispatch_instruction->x_groups, dispatch_instruction->y_groups, dispatch_instruction->z_groups);
				instruction_data_cursor += sizeof(ComputeListDispatchInstruction);
			} break;
			case ComputeListInstruction::TYPE_DISPATCH_INDIRECT: {
				const ComputeListDispatchIndirectInstruction *dispatch_indirect_instruction = reinterpret_cast<const ComputeListDispatchIndirectInstruction *>(instruction);
				print_line("\tDISPATCH INDIRECT BUFFER ID", itos(dispatch_indirect_instruction->buffer.id), "OFFSET", dispatch_indirect_instruction->offset);
				instruction_data_cursor += sizeof(ComputeListDispatchIndirectInstruction);
			} break;
			case ComputeListInstruction::TYPE_SET_PUSH_CONSTANT: {
				const ComputeListSetPushConstantInstruction *set_push_constant_instruction = reinterpret_cast<const ComputeListSetPushConstantInstruction *>(instruction);
				print_line("\tSET PUSH CONSTANT SIZE", set_push_constant_instruction->size);
				instruction_data_cursor += sizeof(ComputeListSetPushConstantInstruction);
				instruction_data_cursor += set_push_constant_instruction->size;
			} break;
			case ComputeListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE: {
				const ComputeListUniformSetPrepareForUseInstruction *uniform_set_prepare_for_use_instruction = reinterpret_cast<const ComputeListUniformSetPrepareForUseInstruction *>(instruction);
				print_line("\tUNIFORM SET PREPARE FOR USE ID", itos(uniform_set_prepare_for_use_instruction->uniform_set.id), "SHADER ID", itos(uniform_set_prepare_for_use_instruction->shader.id), "INDEX", itos(uniform_set_prepare_for_use_instruction->set_index));
				instruction_data_cursor += sizeof(ComputeListUniformSetPrepareForUseInstruction);
			} break;
			case ComputeListInstruction::TYPE_MEMORY_BARRIER: {
				print_line("\tMEMORY BARRIER");
				instruction_data_cursor += sizeof(ComputeListInstruction);
			} break;
			case ComputeListInstruction::TYPE_MEMORY_BARRIER_COMPUTE_ONLY: {
				print_line("\tMEMORY BARRIER (COMPUTE ONLY)");
				instruction_data_cursor += sizeof(ComputeListInstruction);
			} break;
			default:
				DEV_ASSERT(false && "Unknown compute list instruction type.");
				return;
		}

		instruction_data_cursor = GRAPH_ALIGN(instruction_data_cursor);
	}
}

void RenderingDeviceGraph::initialize(RDD *p_driver, RenderPassCreationFunction p_render_pass_creation_function, uint32_t p_frame_count, RDD::CommandQueueFamilyID p_secondary_command_queue_family, uint32_t p_secondary_command_buffers_per_frame) {
	DEV_ASSERT(p_driver != nullptr);
	DEV_ASSERT(p_render_pass_creation_function != nullptr);
	DEV_ASSERT(p_frame_count > 0);

	driver = p_driver;
	driver_workarounds = p_driver->get_driver_workarounds();
	render_pass_creation_function = p_render_pass_creation_function;
	frames.resize(p_frame_count);

	for (uint32_t i = 0; i < p_frame_count; i++) {
		frames[i].secondary_command_buffers.resize(p_secondary_command_buffers_per_frame);

		for (uint32_t j = 0; j < p_secondary_command_buffers_per_frame; j++) {
			SecondaryCommandBuffer &secondary = frames[i].secondary_command_buffers[j];
			secondary.command_pool = driver->command_pool_create(p_secondary_command_queue_family, RDD::COMMAND_BUFFER_TYPE_SECONDARY);
			secondary.command_buffer = driver->command_buffer_create(secondary.command_pool);
			secondary.task = WorkerThreadPool::INVALID_TASK_ID;
		}
	}

	driver_honors_barriers = driver->api_trait_get(RDD::API_TRAIT_HONORS_PIPELINE_BARRIERS);
	driver_clears_with_copy_engine = driver->api_trait_get(RDD::API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE);
	driver_buffers_require_transitions = driver->api_trait_get(RDD::API_TRAIT_BUFFERS_REQUIRE_TRANSITIONS);
	driver_coalesce_compute_passes = driver->api_trait_get(RDD::API_TRAIT_COALESCE_COMPUTE_PASSES);
	driver_uses_level_fences = driver->api_trait_get(RDD::API_TRAIT_LEVEL_FENCE_SYNCHRONIZATION);
	driver_compute_batch_transfers = driver->supports_compute_batch_transfers();
}

void RenderingDeviceGraph::finalize() {
	_cancel_pending_wave_status_commands();
	if (!frames.is_empty()) {
		_wait_for_secondary_command_buffer_tasks();
	}

	for (Frame &f : frames) {
		for (SecondaryCommandBuffer &secondary : f.secondary_command_buffers) {
			if (secondary.command_pool.id != 0) {
				driver->command_pool_free(secondary.command_pool);
			}
		}
	}

	frames.clear();
}

void RenderingDeviceGraph::begin(bool p_primary_command_buffer_begun) {
	_cancel_pending_wave_status_commands();
	primary_command_buffer_begun = p_primary_command_buffer_begun;
	command_buffer_begin_failed = !p_primary_command_buffer_begun;
	graph_end_called = false;
	command_data.clear();
	command_data_offsets.clear();
	command_buffer_slots.clear();
	command_buffer_ids.clear();
	compute_record_offsets.clear();
	compute_record_offsets_sorted = true;
	draw_record_offsets.clear();
	compute_list_command_indices.clear();
	draw_list_command_indices.clear();
	command_buffer_begun.clear();
	command_normalization_barriers.clear();
	command_transition_barriers.clear();
	command_buffer_barriers.clear();
	command_acceleration_structure_barriers.clear();
	command_label_chars.clear();
	command_label_colors.clear();
	command_label_offsets.clear();
	command_list_nodes.clear();
	read_slice_list_nodes.clear();
	write_slice_list_nodes.clear();
	command_count = 0;
	command_label_count = 0;
	command_timestamp_index = -1;
	command_synchronization_index = -1;
	command_synchronization_pending = false;
	command_label_index = -1;
	frames[frame].secondary_command_buffers_used = 0;
	draw_instruction_list.index = 0;
	compute_instruction_list.index = 0;
	tracking_frame++;

#ifdef DEV_ENABLED
	write_dependency_counters.clear();
#endif
}

void RenderingDeviceGraph::add_blas_build(RDD::AccelerationStructureID p_acceleration_structure, RDD::BufferID p_scratch_buffer, ResourceTracker *p_dst_tracker, VectorView<ResourceTracker *> p_src_trackers) {
	int32_t command_index;
	RecordedBottomLevelAccelerationStructureBuildCommand *command = static_cast<RecordedBottomLevelAccelerationStructureBuildCommand *>(_allocate_command(sizeof(RecordedBottomLevelAccelerationStructureBuildCommand), command_index));
	command->type = RecordedCommand::TYPE_BOTTOM_LEVEL_ACCELERATION_STRUCTURE_BUILD;
	command->self_stages = RDD::PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT;
	command->acceleration_structure = p_acceleration_structure;
	command->scratch_buffer = p_scratch_buffer;

	thread_local LocalVector<ResourceTracker *> trackers;
	thread_local LocalVector<ResourceUsage> usages;

	// Sources and destination.
	uint32_t resource_count = p_src_trackers.size() + 1;
	trackers.resize(resource_count);
	usages.resize(resource_count);

	for (uint32_t i = 0; i < p_src_trackers.size(); ++i) {
		trackers[i] = p_src_trackers[i];
		usages[i] = RESOURCE_USAGE_STORAGE_BUFFER_READ;
	}

	trackers[resource_count - 1] = p_dst_tracker;
	usages[resource_count - 1] = RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ_WRITE;

	_add_command_to_graph(trackers.ptr(), usages.ptr(), usages.size(), command_index, command);
}

void RenderingDeviceGraph::add_tlas_build(RDD::AccelerationStructureID p_acceleration_structure, RDD::BufferID p_scratch_buffer, RDD::BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count, ResourceTracker *p_dst_tracker, VectorView<ResourceTracker *> p_src_trackers) {
	int32_t command_index;
	RecordedTopLevelAccelerationStructureBuildCommand *command = static_cast<RecordedTopLevelAccelerationStructureBuildCommand *>(_allocate_command(sizeof(RecordedTopLevelAccelerationStructureBuildCommand), command_index));
	command->type = RecordedCommand::TYPE_TOP_LEVEL_ACCELERATION_STRUCTURE_BUILD;
	command->self_stages = RDD::PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT;
	command->acceleration_structure = p_acceleration_structure;
	command->scratch_buffer = p_scratch_buffer;
	command->instance_buffer = p_instance_buffer;
	command->instance_offset = p_instance_offset;
	command->instance_count = p_instance_count;

	thread_local LocalVector<ResourceTracker *> trackers;
	thread_local LocalVector<ResourceUsage> usages;

	// Sources and destination.
	uint32_t resource_count = p_src_trackers.size() + 1;
	trackers.resize(resource_count);
	usages.resize(resource_count);

	for (uint32_t i = 0; i < p_src_trackers.size(); ++i) {
		trackers[i] = p_src_trackers[i];
		usages[i] = RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ;
	}

	trackers[resource_count - 1] = p_dst_tracker;
	usages[resource_count - 1] = RESOURCE_USAGE_ACCELERATION_STRUCTURE_READ_WRITE;

	_add_command_to_graph(trackers.ptr(), usages.ptr(), usages.size(), command_index, command);
}

void RenderingDeviceGraph::add_buffer_clear(RDD::BufferID p_dst, ResourceTracker *p_dst_tracker, uint32_t p_offset, uint32_t p_size) {
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	RecordedBufferClearCommand *command = static_cast<RecordedBufferClearCommand *>(_allocate_command(sizeof(RecordedBufferClearCommand), command_index));
	command->type = RecordedCommand::TYPE_BUFFER_CLEAR;
	command->buffer = p_dst;
	command->offset = p_offset;
	command->size = p_size;

	ResourceUsage usage;
	if (driver_clears_with_copy_engine) {
		command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
		usage = RESOURCE_USAGE_COPY_TO;
	} else {
		// If the driver is uncapable of using the copy engine for clearing the buffer (e.g. D3D12), we must transition it to storage buffer read/write usage.
		command->self_stages = RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT;
		usage = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
	}

	_add_command_to_graph(&p_dst_tracker, &usage, 1, command_index, command);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_clear_batch(VectorView<RecordedBufferBatchClear> p_clears, VectorView<ResourceTracker *> p_unique_dst_trackers) {
	if (p_clears.size() == 0) {
		return RecordHandle();
	}
	const size_t clears_bytes = size_t(p_clears.size()) * sizeof(RecordedBufferBatchClear);
	const uint64_t command_size = sizeof(RecordedBufferClearBatchCommand) + clears_bytes;
	int32_t command_index;
	RecordedBufferClearBatchCommand *command = static_cast<RecordedBufferClearBatchCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_BUFFER_CLEAR_BATCH;
	command->clears_count = p_clears.size();
	memcpy(static_cast<void *>(command->clears()), p_clears.ptr(), clears_bytes);

	ResourceUsage usage;
	if (driver_compute_batch_transfers) {
		command->self_stages = RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT;
		usage = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
	} else if (driver_clears_with_copy_engine) {
		command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
		usage = RESOURCE_USAGE_COPY_TO;
	} else {
		command->self_stages = RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT;
		usage = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
	}

	if (p_unique_dst_trackers.size() > 0) {
		thread_local LocalVector<ResourceUsage> tls_clear_usages;
		if (tls_clear_usages.size() < p_unique_dst_trackers.size() || tls_clear_usages[0] != usage) {
			tls_clear_usages.resize(p_unique_dst_trackers.size());
			for (uint32_t i = 0; i < tls_clear_usages.size(); ++i) {
				tls_clear_usages[i] = usage;
			}
		}
		_add_command_to_graph(const_cast<ResourceTracker **>(p_unique_dst_trackers.ptr()), tls_clear_usages.ptr(), p_unique_dst_trackers.size(), command_index, command);
	} else {
		_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_copy(RDD::BufferID p_src, ResourceTracker *p_src_tracker, RDD::BufferID p_dst, ResourceTracker *p_dst_tracker, RDD::BufferCopyRegion p_region) {
	// Source tracker is allowed to be null as it could be a read-only buffer.
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	RecordedBufferCopyCommand *command = static_cast<RecordedBufferCopyCommand *>(_allocate_command(sizeof(RecordedBufferCopyCommand), command_index));
	command->type = RecordedCommand::TYPE_BUFFER_COPY;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->source = p_src;
	command->destination = p_dst;
	command->region = p_region;

	ResourceTracker *trackers[2] = { p_dst_tracker, p_src_tracker };
	ResourceUsage usages[2] = { RESOURCE_USAGE_COPY_TO, RESOURCE_USAGE_COPY_FROM };
	_add_command_to_graph(trackers, usages, p_src_tracker != nullptr ? 2 : 1, command_index, command);
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_get_data(RDD::BufferID p_src, ResourceTracker *p_src_tracker, RDD::BufferID p_dst, RDD::BufferCopyRegion p_region) {
	// Source tracker is allowed to be null as it could be a read-only buffer.
	int32_t command_index;
	RecordedBufferGetDataCommand *command = static_cast<RecordedBufferGetDataCommand *>(_allocate_command(sizeof(RecordedBufferGetDataCommand), command_index));
	command->type = RecordedCommand::TYPE_BUFFER_GET_DATA;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->source = p_src;
	command->destination = p_dst;
	command->region = p_region;

	if (p_src_tracker != nullptr) {
		ResourceUsage usage = RESOURCE_USAGE_COPY_FROM;
		_add_command_to_graph(&p_src_tracker, &usage, 1, command_index, command);
	} else {
		_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_update(RDD::BufferID p_dst, ResourceTracker *p_dst_tracker, VectorView<RecordedBufferCopy> p_buffer_copies) {
	DEV_ASSERT(p_dst_tracker != nullptr);

	size_t buffer_copies_size = p_buffer_copies.size() * sizeof(RecordedBufferCopy);
	uint64_t command_size = sizeof(RecordedBufferUpdateCommand) + buffer_copies_size;
	int32_t command_index;
	RecordedBufferUpdateCommand *command = static_cast<RecordedBufferUpdateCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_BUFFER_UPDATE;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->destination = p_dst;
	command->buffer_copies_count = p_buffer_copies.size();

	RecordedBufferCopy *buffer_copies = command->buffer_copies();
	for (uint32_t i = 0; i < command->buffer_copies_count; i++) {
		buffer_copies[i] = p_buffer_copies[i];
	}

	ResourceUsage buffer_usage = RESOURCE_USAGE_COPY_TO;
	_add_command_to_graph(&p_dst_tracker, &buffer_usage, 1, command_index, command);
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_get_data_batch(VectorView<RecordedBufferBatchCopy> p_copies, VectorView<ResourceTracker *> p_unique_src_trackers) {
	if (p_copies.size() == 0) {
		return RecordHandle();
	}
	const size_t copies_bytes = size_t(p_copies.size()) * sizeof(RecordedBufferBatchCopy);
	const uint64_t command_size = sizeof(RecordedBufferBatchCommand) + copies_bytes;
	int32_t command_index;
	RecordedBufferBatchCommand *command = static_cast<RecordedBufferBatchCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_BUFFER_GET_DATA_BATCH;
	command->self_stages = driver_compute_batch_transfers ? RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT : RDD::PIPELINE_STAGE_COPY_BIT;
	command->copies_count = p_copies.size();
	for (uint32_t i = 0; i < p_copies.size(); ++i) {
		command->copies()[i] = p_copies[i];
	}

	if (p_unique_src_trackers.size() > 0) {
		const ResourceUsage read_usage = driver_compute_batch_transfers ? RESOURCE_USAGE_STORAGE_BUFFER_READ : RESOURCE_USAGE_COPY_FROM;
		thread_local LocalVector<ResourceUsage> tls_read_usages;
		if (tls_read_usages.size() < p_unique_src_trackers.size() || tls_read_usages[0] != read_usage) {
			tls_read_usages.resize(p_unique_src_trackers.size());
			for (uint32_t i = 0; i < tls_read_usages.size(); ++i) {
				tls_read_usages[i] = read_usage;
			}
		}
		_add_command_to_graph(const_cast<ResourceTracker **>(p_unique_src_trackers.ptr()), tls_read_usages.ptr(), p_unique_src_trackers.size(), command_index, command);
	} else {
		_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_buffer_update_batch(VectorView<RecordedBufferBatchCopy> p_copies, VectorView<ResourceTracker *> p_unique_dst_trackers) {
	if (p_copies.size() == 0) {
		return RecordHandle();
	}
	const size_t copies_bytes = size_t(p_copies.size()) * sizeof(RecordedBufferBatchCopy);
	const uint64_t command_size = sizeof(RecordedBufferBatchCommand) + copies_bytes;
	int32_t command_index;
	RecordedBufferBatchCommand *command = static_cast<RecordedBufferBatchCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_BUFFER_UPDATE_BATCH;
	command->self_stages = driver_compute_batch_transfers ? RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT : RDD::PIPELINE_STAGE_COPY_BIT;
	command->copies_count = p_copies.size();
	for (uint32_t i = 0; i < p_copies.size(); ++i) {
		command->copies()[i] = p_copies[i];
	}

	if (p_unique_dst_trackers.size() > 0) {
		const ResourceUsage write_usage = driver_compute_batch_transfers ? RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE : RESOURCE_USAGE_COPY_TO;
		thread_local LocalVector<ResourceUsage> tls_write_usages;
		if (tls_write_usages.size() < p_unique_dst_trackers.size() || tls_write_usages[0] != write_usage) {
			tls_write_usages.resize(p_unique_dst_trackers.size());
			for (uint32_t i = 0; i < tls_write_usages.size(); ++i) {
				tls_write_usages[i] = write_usage;
			}
		}
		_add_command_to_graph(const_cast<ResourceTracker **>(p_unique_dst_trackers.ptr()), tls_write_usages.ptr(), p_unique_dst_trackers.size(), command_index, command);
	} else {
		_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_wave_status_gather(
		RDD::BufferID p_dst_buffer,
		uint64_t p_dst_slot_byte_offset,
		uint64_t p_wave_exec_seq,
		uint32_t p_fault_count,
		uint32_t p_gate_count,
		uint32_t p_count_count,
		VectorView<RDD::WaveStatusGatherDesc> p_gathers,
		VectorView<ResourceTracker *> p_unique_src_trackers,
		RDD::WaveCompletionCallback p_completion_callback,
		void *p_completion_userdata) {
	const size_t gathers_bytes = size_t(p_gathers.size()) * sizeof(RDD::WaveStatusGatherDesc);
	const uint64_t command_size = sizeof(RecordedWaveStatusGatherCommand) + gathers_bytes;
	int32_t command_index;
	RecordedWaveStatusGatherCommand *command = static_cast<RecordedWaveStatusGatherCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_WAVE_STATUS_GATHER;
	command->self_stages = driver_compute_batch_transfers ? BitField<RDD::PipelineStageBits>(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT) : BitField<RDD::PipelineStageBits>(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT | RDD::PIPELINE_STAGE_COPY_BIT);
	command->dst_buffer = p_dst_buffer;
	command->dst_slot_byte_offset = p_dst_slot_byte_offset;
	command->wave_exec_seq = p_wave_exec_seq;
	command->fault_count = p_fault_count;
	command->gate_count = p_gate_count;
	command->count_count = p_count_count;
	command->gathers_count = p_gathers.size();
	command->completion_callback = p_completion_callback;
	command->completion_userdata = p_completion_userdata;
	for (uint32_t i = 0; i < p_gathers.size(); ++i) {
		command->gathers()[i] = p_gathers[i];
	}
	if (p_completion_callback != nullptr) {
		pending_wave_status_commands.push_back(uint32_t(command_index));
	}
	if (p_unique_src_trackers.size() > 0) {
		const ResourceUsage read_usage = driver_compute_batch_transfers ? RESOURCE_USAGE_STORAGE_BUFFER_READ : RESOURCE_USAGE_COPY_FROM;
		thread_local LocalVector<ResourceUsage> tls_read_usages;
		if (tls_read_usages.size() < p_unique_src_trackers.size() || tls_read_usages[0] != read_usage) {
			tls_read_usages.resize(p_unique_src_trackers.size());
			for (uint32_t i = 0; i < tls_read_usages.size(); ++i) {
				tls_read_usages[i] = read_usage;
			}
		}
		_add_command_to_graph(const_cast<ResourceTracker **>(p_unique_src_trackers.ptr()), tls_read_usages.ptr(), p_unique_src_trackers.size(), command_index, command);
	} else {
		_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

void RenderingDeviceGraph::add_driver_callback(RDD::DriverCallback p_callback, void *p_userdata, VectorView<ResourceTracker *> p_trackers, VectorView<RenderingDeviceGraph::ResourceUsage> p_usages) {
	DEV_ASSERT(p_trackers.size() == p_usages.size());

	int32_t command_index;
	RecordedDriverCallbackCommand *command = static_cast<RecordedDriverCallbackCommand *>(_allocate_command(sizeof(RecordedDriverCallbackCommand), command_index));
	command->type = RecordedCommand::TYPE_DRIVER_CALLBACK;
	command->callback = p_callback;
	command->userdata = p_userdata;
	_add_command_to_graph((ResourceTracker **)p_trackers.ptr(), (ResourceUsage *)p_usages.ptr(), p_trackers.size(), command_index, command);
}

void RenderingDeviceGraph::add_raytracing_list_begin() {
	raytracing_instruction_list.clear();
	raytracing_instruction_list.index++;
}

void RenderingDeviceGraph::add_raytracing_list_bind_pipeline(RDD::RaytracingPipelineID p_pipeline) {
	RaytracingListBindPipelineInstruction *instruction = reinterpret_cast<RaytracingListBindPipelineInstruction *>(_allocate_raytracing_list_instruction(sizeof(RaytracingListBindPipelineInstruction)));
	instruction->type = RaytracingListInstruction::TYPE_BIND_PIPELINE;
	instruction->pipeline = p_pipeline;
	raytracing_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_RAY_TRACING_SHADER_BIT);
}

void RenderingDeviceGraph::add_raytracing_list_bind_uniform_set(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index) {
	RaytracingListBindUniformSetInstruction *instruction = reinterpret_cast<RaytracingListBindUniformSetInstruction *>(_allocate_raytracing_list_instruction(sizeof(RaytracingListBindUniformSetInstruction)));
	instruction->type = RaytracingListInstruction::TYPE_BIND_UNIFORM_SET;
	instruction->shader = p_shader;
	instruction->uniform_set = p_uniform_set;
	instruction->set_index = set_index;
}

void RenderingDeviceGraph::add_raytracing_list_set_push_constant(RDD::ShaderID p_shader, const void *p_data, uint32_t p_data_size) {
	uint32_t instruction_size = sizeof(RaytracingListSetPushConstantInstruction) + p_data_size;
	RaytracingListSetPushConstantInstruction *instruction = reinterpret_cast<RaytracingListSetPushConstantInstruction *>(_allocate_raytracing_list_instruction(instruction_size));
	instruction->type = RaytracingListInstruction::TYPE_SET_PUSH_CONSTANT;
	instruction->size = p_data_size;
	instruction->shader = p_shader;
	memcpy(instruction->data(), p_data, p_data_size);
}

void RenderingDeviceGraph::add_raytracing_list_trace_rays(const RDD::ShaderBindingTable &p_raygen_sbt, const RDD::ShaderBindingTable &p_miss_sbt, const RDD::ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	RaytracingListTraceRaysInstruction *instruction = reinterpret_cast<RaytracingListTraceRaysInstruction *>(_allocate_raytracing_list_instruction(sizeof(RaytracingListTraceRaysInstruction)));
	instruction->type = RaytracingListInstruction::TYPE_TRACE_RAYS;
	instruction->raygen_sbt = p_raygen_sbt;
	instruction->miss_sbt = p_miss_sbt;
	instruction->hit_sbt = p_hit_sbt;
	instruction->width = p_width;
	instruction->height = p_height;
	instruction->depth = p_depth;
}

void RenderingDeviceGraph::add_raytracing_list_uniform_set_prepare_for_use(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index) {
	RaytracingListUniformSetPrepareForUseInstruction *instruction = reinterpret_cast<RaytracingListUniformSetPrepareForUseInstruction *>(_allocate_raytracing_list_instruction(sizeof(RaytracingListUniformSetPrepareForUseInstruction)));
	instruction->type = RaytracingListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE;
	instruction->shader = p_shader;
	instruction->uniform_set = p_uniform_set;
	instruction->set_index = set_index;
}

void RenderingDeviceGraph::add_raytracing_list_usage(ResourceTracker *p_tracker, ResourceUsage p_usage) {
	DEV_ASSERT(p_tracker != nullptr);

	p_tracker->reset_if_outdated(tracking_frame);

	if (p_tracker->raytracing_list_index != raytracing_instruction_list.index) {
		raytracing_instruction_list.command_trackers.push_back(p_tracker);
		raytracing_instruction_list.command_tracker_usages.push_back(p_usage);
		p_tracker->raytracing_list_index = raytracing_instruction_list.index;
		p_tracker->raytracing_list_usage = p_usage;
	}
#ifdef DEV_ENABLED
	else if (p_tracker->raytracing_list_usage != p_usage) {
		ERR_FAIL_MSG(vformat("Tracker can't have more than one type of usage in the same raytracing list. Raytracing list usage is %d and the requested usage is %d.", p_tracker->raytracing_list_usage, p_usage));
	}
#endif
}

void RenderingDeviceGraph::add_raytracing_list_usages(VectorView<ResourceTracker *> p_trackers, VectorView<ResourceUsage> p_usages) {
	DEV_ASSERT(p_trackers.size() == p_usages.size());

	for (uint32_t i = 0; i < p_trackers.size(); i++) {
		add_raytracing_list_usage(p_trackers[i], p_usages[i]);
	}
}

void RenderingDeviceGraph::add_raytracing_list_end() {
	int32_t command_index;
	uint32_t instruction_data_size = raytracing_instruction_list.data.size();
	uint32_t command_size = sizeof(RecordedRaytracingListCommand) + instruction_data_size;
	RecordedRaytracingListCommand *command = static_cast<RecordedRaytracingListCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_RAYTRACING_LIST;
	command->self_stages = raytracing_instruction_list.stages;
	command->instruction_data_size = instruction_data_size;
	if (instruction_data_size != 0) {
		memcpy(command->instruction_data(), raytracing_instruction_list.data.ptr(), instruction_data_size);
	}
	_add_command_to_graph(raytracing_instruction_list.command_trackers.ptr(), raytracing_instruction_list.command_tracker_usages.ptr(), raytracing_instruction_list.command_trackers.size(), command_index, command);
}

void RenderingDeviceGraph::add_compute_list_begin(RDD::BreadcrumbMarker p_phase, uint32_t p_breadcrumb_data) {
	compute_instruction_list.clear();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	compute_instruction_list.breadcrumb = p_breadcrumb_data | (p_phase & ((1 << 16) - 1));
#endif
	compute_instruction_list.index++;
}

void RenderingDeviceGraph::add_compute_list_bind_pipeline(RDD::PipelineID p_pipeline) {
	ComputeListBindPipelineInstruction *instruction = reinterpret_cast<ComputeListBindPipelineInstruction *>(_allocate_compute_list_instruction(sizeof(ComputeListBindPipelineInstruction)));
	instruction->type = ComputeListInstruction::TYPE_BIND_PIPELINE;
	instruction->pipeline = p_pipeline;
	compute_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT);
}

void RenderingDeviceGraph::add_compute_list_bind_uniform_set(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index, bool p_has_dynamic_buffers) {
	add_compute_list_bind_uniform_sets(p_shader, VectorView(&p_uniform_set, 1), set_index, 1, p_has_dynamic_buffers);
}

void RenderingDeviceGraph::add_compute_list_bind_uniform_sets(RDD::ShaderID p_shader, VectorView<RDD::UniformSetID> p_uniform_sets, uint32_t p_first_set_index, uint32_t p_set_count, bool p_has_dynamic_buffers) {
	DEV_ASSERT(p_uniform_sets.size() >= p_set_count);

	uint32_t instruction_size = sizeof(ComputeListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * p_set_count;
	ComputeListBindUniformSetsInstruction *instruction = reinterpret_cast<ComputeListBindUniformSetsInstruction *>(_allocate_compute_list_instruction(instruction_size));
	instruction->type = ComputeListInstruction::TYPE_BIND_UNIFORM_SETS;
	instruction->shader = p_shader;
	instruction->first_set_index = p_first_set_index;
	instruction->set_count = p_set_count;
	instruction->dynamic_offsets_mask = p_has_dynamic_buffers ? driver->uniform_sets_get_dynamic_offsets(p_uniform_sets, p_shader, p_first_set_index, p_set_count) : 0u;

	RDD::UniformSetID *ids = instruction->uniform_set_ids();
	for (uint32_t i = 0; i < p_set_count; i++) {
		ids[i] = p_uniform_sets[i];
	}
}

void RenderingDeviceGraph::add_compute_list_bind_uniform_sets_static(RDD::ShaderID p_shader, VectorView<RDD::UniformSetID> p_uniform_sets, uint32_t p_first_set_index, uint32_t p_set_count) {
	DEV_ASSERT(p_uniform_sets.size() >= p_set_count);

	uint32_t instruction_size = sizeof(ComputeListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * p_set_count;
	ComputeListBindUniformSetsInstruction *instruction = reinterpret_cast<ComputeListBindUniformSetsInstruction *>(_allocate_compute_list_instruction(instruction_size));
	instruction->type = ComputeListInstruction::TYPE_BIND_UNIFORM_SETS;
	instruction->shader = p_shader;
	instruction->first_set_index = p_first_set_index;
	instruction->set_count = p_set_count;
	instruction->dynamic_offsets_mask = 0u;

	RDD::UniformSetID *ids = instruction->uniform_set_ids();
	for (uint32_t i = 0; i < p_set_count; i++) {
		ids[i] = p_uniform_sets[i];
	}
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_compute_list_dispatch(uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	const uint32_t instruction_offset = GRAPH_ALIGN(compute_instruction_list.data.size());
	_insert_compute_record_offset((uint64_t(compute_instruction_list.index) << 32) | instruction_offset);
	ComputeListDispatchInstruction *instruction = reinterpret_cast<ComputeListDispatchInstruction *>(_allocate_compute_list_instruction(sizeof(ComputeListDispatchInstruction)));
	instruction->type = ComputeListInstruction::TYPE_DISPATCH;
	instruction->x_groups = p_x_groups;
	instruction->y_groups = p_y_groups;
	instruction->z_groups = p_z_groups;
	return { graph_instance, uint64_t(tracking_frame), 2, uint32_t(compute_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_compute_list_dispatch_indirect(RDD::BufferID p_buffer, uint32_t p_offset) {
	const uint32_t instruction_offset = GRAPH_ALIGN(compute_instruction_list.data.size());
	_insert_compute_record_offset((uint64_t(compute_instruction_list.index) << 32) | instruction_offset);
	ComputeListDispatchIndirectInstruction *instruction = reinterpret_cast<ComputeListDispatchIndirectInstruction *>(_allocate_compute_list_instruction(sizeof(ComputeListDispatchIndirectInstruction)));
	instruction->type = ComputeListInstruction::TYPE_DISPATCH_INDIRECT;
	instruction->buffer = p_buffer;
	instruction->offset = p_offset;
	compute_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
	return { graph_instance, uint64_t(tracking_frame), 2, uint32_t(compute_instruction_list.index), instruction_offset };
}

void RenderingDeviceGraph::add_compute_list_set_push_constant(RDD::ShaderID p_shader, const void *p_data, uint32_t p_data_size) {
	uint32_t instruction_size = sizeof(ComputeListSetPushConstantInstruction) + p_data_size;
	ComputeListSetPushConstantInstruction *instruction = reinterpret_cast<ComputeListSetPushConstantInstruction *>(_allocate_compute_list_instruction(instruction_size));
	instruction->type = ComputeListInstruction::TYPE_SET_PUSH_CONSTANT;
	instruction->size = p_data_size;
	instruction->shader = p_shader;
	memcpy(instruction->data(), p_data, p_data_size);
}

void RenderingDeviceGraph::add_compute_list_uniform_set_prepare_for_use(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index) {
	ComputeListUniformSetPrepareForUseInstruction *instruction = reinterpret_cast<ComputeListUniformSetPrepareForUseInstruction *>(_allocate_compute_list_instruction(sizeof(ComputeListUniformSetPrepareForUseInstruction)));
	instruction->type = ComputeListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE;
	instruction->shader = p_shader;
	instruction->uniform_set = p_uniform_set;
	instruction->set_index = set_index;
}

void RenderingDeviceGraph::add_compute_list_memory_barrier() {
	ComputeListInstruction *instruction = _allocate_compute_list_instruction(sizeof(ComputeListInstruction));
	instruction->type = ComputeListInstruction::TYPE_MEMORY_BARRIER;
}

void RenderingDeviceGraph::add_compute_list_usage(ResourceTracker *p_tracker, ResourceUsage p_usage) {
	DEV_ASSERT(p_tracker != nullptr);

	p_tracker->reset_if_outdated(tracking_frame);

	if (p_tracker->compute_list_index != compute_instruction_list.index) {
		p_tracker->compute_list_pos = compute_instruction_list.command_trackers.size();
		compute_instruction_list.command_trackers.push_back(p_tracker);
		p_tracker->compute_list_usage_index = compute_instruction_list.command_tracker_usages.size();
		compute_instruction_list.command_tracker_usages.push_back(p_usage);
		p_tracker->compute_list_index = compute_instruction_list.index;
		p_tracker->compute_list_usage = p_usage;
	} else {
		ResourceUsage &merged = compute_instruction_list.command_tracker_usages[p_tracker->compute_list_usage_index];
		_merge_list_usage(merged, p_usage);
		p_tracker->compute_list_usage = merged;
	}
}

void RenderingDeviceGraph::add_compute_list_usages(VectorView<ResourceTracker *> p_trackers, VectorView<ResourceUsage> p_usages) {
	DEV_ASSERT(p_trackers.size() == p_usages.size());

	for (uint32_t i = 0; i < p_trackers.size(); i++) {
		add_compute_list_usage(p_trackers[i], p_usages[i]);
	}
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_compute_list_end() {
	if (compute_instruction_list.data.is_empty()) {
		return RecordHandle();
	}
	int32_t command_index;
	uint32_t instruction_data_size = compute_instruction_list.data.size();
	uint32_t command_size = sizeof(RecordedComputeListCommand) + instruction_data_size;
	RecordedComputeListCommand *command = static_cast<RecordedComputeListCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_COMPUTE_LIST;
	command->list_index = uint32_t(compute_instruction_list.index);
	command->self_stages = compute_instruction_list.stages;
	command->instruction_data_size = instruction_data_size;
	if (instruction_data_size != 0) {
		memcpy(command->instruction_data(), compute_instruction_list.data.ptr(), instruction_data_size);
	}
	_add_command_to_graph(compute_instruction_list.command_trackers.ptr(), compute_instruction_list.command_tracker_usages.ptr(), compute_instruction_list.command_trackers.size(), command_index, command);
	const uint32_t list_idx = uint32_t(compute_instruction_list.index);
	if (list_idx >= compute_list_command_indices.size()) {
		const uint32_t prev_size = compute_list_command_indices.size();
		compute_list_command_indices.resize(list_idx + 1u);
		for (uint32_t k = prev_size; k < list_idx; ++k) {
			compute_list_command_indices[k] = UINT32_MAX;
		}
	}
	compute_list_command_indices[list_idx] = uint32_t(command_index);
	return { graph_instance, uint64_t(tracking_frame), 4, uint32_t(command_index), 0 };
}

void RenderingDeviceGraph::PrecompiledComputeList::emit_bind_pipeline(RDD::PipelineID p_pipeline) {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	instructions.resize_uninitialized(offset + sizeof(ComputeListBindPipelineInstruction));
	ComputeListBindPipelineInstruction *instruction = reinterpret_cast<ComputeListBindPipelineInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_BIND_PIPELINE;
	instruction->pipeline = p_pipeline;
	stages.set_flag(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT);
}

uint32_t RenderingDeviceGraph::PrecompiledComputeList::emit_bind_uniform_sets_static(RDD::ShaderID p_shader, VectorView<RDD::UniformSetID> p_uniform_sets, uint32_t p_first_set_index, uint32_t p_set_count) {
	DEV_ASSERT(p_uniform_sets.size() >= p_set_count);
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	const uint32_t instruction_size = sizeof(ComputeListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * p_set_count;
	instructions.resize_uninitialized(offset + instruction_size);
	ComputeListBindUniformSetsInstruction *instruction = reinterpret_cast<ComputeListBindUniformSetsInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_BIND_UNIFORM_SETS;
	instruction->shader = p_shader;
	instruction->first_set_index = p_first_set_index;
	instruction->set_count = p_set_count;
	instruction->dynamic_offsets_mask = 0u;
	RDD::UniformSetID *ids = instruction->uniform_set_ids();
	for (uint32_t i = 0; i < p_set_count; ++i) {
		ids[i] = p_uniform_sets[i];
	}
	return offset + uint32_t(sizeof(ComputeListBindUniformSetsInstruction));
}

uint32_t RenderingDeviceGraph::PrecompiledComputeList::emit_set_push_constant(RDD::ShaderID p_shader, const void *p_data, uint32_t p_data_size) {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	const uint32_t instruction_size = sizeof(ComputeListSetPushConstantInstruction) + p_data_size;
	instructions.resize_uninitialized(offset + instruction_size);
	ComputeListSetPushConstantInstruction *instruction = reinterpret_cast<ComputeListSetPushConstantInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_SET_PUSH_CONSTANT;
	instruction->size = p_data_size;
	instruction->shader = p_shader;
	if (p_data_size > 0u) {
		if (p_data != nullptr) {
			memcpy(instruction->data(), p_data, p_data_size);
		} else {
			memset(instruction->data(), 0, p_data_size);
		}
	}
	return offset + uint32_t(sizeof(ComputeListSetPushConstantInstruction));
}

void RenderingDeviceGraph::PrecompiledComputeList::emit_dispatch(uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	instructions.resize_uninitialized(offset + sizeof(ComputeListDispatchInstruction));
	ComputeListDispatchInstruction *instruction = reinterpret_cast<ComputeListDispatchInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_DISPATCH;
	instruction->x_groups = p_x_groups;
	instruction->y_groups = p_y_groups;
	instruction->z_groups = p_z_groups;
}

void RenderingDeviceGraph::PrecompiledComputeList::emit_dispatch_indirect(RDD::BufferID p_buffer, uint32_t p_offset) {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	instructions.resize_uninitialized(offset + sizeof(ComputeListDispatchIndirectInstruction));
	ComputeListDispatchIndirectInstruction *instruction = reinterpret_cast<ComputeListDispatchIndirectInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_DISPATCH_INDIRECT;
	instruction->buffer = p_buffer;
	instruction->offset = p_offset;
	stages.set_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
}

void RenderingDeviceGraph::PrecompiledComputeList::emit_memory_barrier() {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	instructions.resize_uninitialized(offset + sizeof(ComputeListInstruction));
	ComputeListInstruction *instruction = reinterpret_cast<ComputeListInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_MEMORY_BARRIER;
}

void RenderingDeviceGraph::PrecompiledComputeList::emit_memory_barrier_compute_only() {
	const uint32_t offset = GRAPH_ALIGN(instructions.size());
	instructions.resize_uninitialized(offset + sizeof(ComputeListInstruction));
	ComputeListInstruction *instruction = reinterpret_cast<ComputeListInstruction *>(&instructions[offset]);
	instruction->type = ComputeListInstruction::TYPE_MEMORY_BARRIER_COMPUTE_ONLY;
}

void RenderingDeviceGraph::PrecompiledComputeList::add_usage(ResourceTracker *p_tracker, ResourceUsage p_usage) {
	if (unlikely(!p_tracker)) {
		return;
	}
	for (uint32_t i = 0; i < trackers.size(); ++i) {
		if (trackers[i] == p_tracker) {
			if (usages[i] == RESOURCE_USAGE_STORAGE_BUFFER_READ && p_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE) {
				usages[i] = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
			} else if (usages[i] == RESOURCE_USAGE_INDIRECT_BUFFER_READ && p_usage == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE) {
				usages[i] = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
			} else if (usages[i] == RESOURCE_USAGE_STORAGE_IMAGE_READ && p_usage == RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE) {
				usages[i] = RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE;
			}
			return;
		}
	}
	trackers.push_back(p_tracker);
	usages.push_back(p_usage);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_precompiled_compute_list(
		const PrecompiledComputeList &p_list,
		VectorView<PrecompiledComputeListPatch> p_patches,
		VectorView<ResourceTracker *> p_extra_trackers,
		VectorView<ResourceUsage> p_extra_usages) {
	DEV_ASSERT(p_list.trackers.size() == p_list.usages.size());
	DEV_ASSERT(p_extra_trackers.size() == p_extra_usages.size());
	int32_t command_index;
	const uint32_t instruction_data_size = p_list.instructions.size();
	const uint32_t command_size = sizeof(RecordedComputeListCommand) + instruction_data_size;
	compute_instruction_list.index++;
	const uint32_t list_idx = uint32_t(compute_instruction_list.index);
	RecordedComputeListCommand *command = static_cast<RecordedComputeListCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_COMPUTE_LIST;
	command->list_index = list_idx;
	command->self_stages = p_list.stages;
	command->instruction_data_size = instruction_data_size;
	if (instruction_data_size != 0u) {
		uint8_t *dst = command->instruction_data();
		memcpy(dst, p_list.instructions.ptr(), instruction_data_size);
		for (uint32_t i = 0; i < p_patches.size(); ++i) {
			const PrecompiledComputeListPatch &patch = p_patches[i];
			if (likely(patch.data != nullptr && patch.byte_size > 0u &&
						patch.byte_offset <= instruction_data_size &&
						patch.byte_size <= instruction_data_size - patch.byte_offset)) {
				memcpy(dst + patch.byte_offset, patch.data, patch.byte_size);
			}
		}
	}
	if (likely(p_extra_trackers.size() == 0u)) {
		_add_command_to_graph(
				const_cast<ResourceTracker **>(p_list.trackers.ptr()),
				const_cast<ResourceUsage *>(p_list.usages.ptr()),
				p_list.trackers.size(),
				command_index,
				command);
	} else {
		thread_local LocalVector<ResourceTracker *> tls_merged_trackers;
		thread_local LocalVector<ResourceUsage> tls_merged_usages;
		const uint32_t base_count = p_list.trackers.size();
		tls_merged_trackers.resize_uninitialized(base_count);
		tls_merged_usages.resize_uninitialized(base_count);
		if (base_count > 0u) {
			memcpy(tls_merged_trackers.ptr(), p_list.trackers.ptr(), size_t(base_count) * sizeof(ResourceTracker *));
			memcpy(tls_merged_usages.ptr(), p_list.usages.ptr(), size_t(base_count) * sizeof(ResourceUsage));
		}
		for (uint32_t i = 0; i < p_extra_trackers.size(); ++i) {
			ResourceTracker *trk = p_extra_trackers[i];
			const ResourceUsage usage = p_extra_usages[i];
			if (unlikely(!trk)) {
				continue;
			}
			bool found = false;
			for (uint32_t j = 0; j < tls_merged_trackers.size(); ++j) {
				if (tls_merged_trackers[j] == trk) {
					if (tls_merged_usages[j] == RESOURCE_USAGE_STORAGE_BUFFER_READ && usage == RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE) {
						tls_merged_usages[j] = RESOURCE_USAGE_STORAGE_BUFFER_READ_WRITE;
					} else if (tls_merged_usages[j] == RESOURCE_USAGE_STORAGE_IMAGE_READ && usage == RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE) {
						tls_merged_usages[j] = RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE;
					}
					found = true;
					break;
				}
			}
			if (!found) {
				tls_merged_trackers.push_back(trk);
				tls_merged_usages.push_back(usage);
			}
		}
		_add_command_to_graph(
				tls_merged_trackers.ptr(),
				tls_merged_usages.ptr(),
				tls_merged_trackers.size(),
				command_index,
				command);
	}
	if (list_idx >= compute_list_command_indices.size()) {
		const uint32_t prev_size = compute_list_command_indices.size();
		compute_list_command_indices.resize(list_idx + 1u);
		for (uint32_t k = prev_size; k < list_idx; ++k) {
			compute_list_command_indices[k] = UINT32_MAX;
		}
	}
	compute_list_command_indices[list_idx] = uint32_t(command_index);
	return { graph_instance, uint64_t(tracking_frame), 4, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_begin(FramebufferCache *p_framebuffer_cache, Rect2i p_region, VectorView<AttachmentOperation> p_attachment_operations, VectorView<RDD::RenderPassClearValue> p_attachment_clear_values, BitField<RDD::PipelineStageBits> p_stages, uint32_t p_breadcrumb, bool p_split_cmd_buffer, VectorView<AttachmentOperation> p_attachment_stencil_operations) {
	return _add_draw_list_begin(p_framebuffer_cache, RDD::RenderPassID(), RDD::FramebufferID(), p_region, p_attachment_operations, p_attachment_stencil_operations, p_attachment_clear_values, p_stages, p_breadcrumb, p_split_cmd_buffer);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_begin(RDD::RenderPassID p_render_pass, RDD::FramebufferID p_framebuffer, Rect2i p_region, VectorView<AttachmentOperation> p_attachment_operations, VectorView<RDD::RenderPassClearValue> p_attachment_clear_values, BitField<RDD::PipelineStageBits> p_stages, uint32_t p_breadcrumb, bool p_split_cmd_buffer, VectorView<AttachmentOperation> p_attachment_stencil_operations) {
	return _add_draw_list_begin(nullptr, p_render_pass, p_framebuffer, p_region, p_attachment_operations, p_attachment_stencil_operations, p_attachment_clear_values, p_stages, p_breadcrumb, p_split_cmd_buffer);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_bind_index_buffer(RDD::BufferID p_buffer, RDD::IndexBufferFormat p_format, uint32_t p_offset) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListBindIndexBufferInstruction *instruction = reinterpret_cast<DrawListBindIndexBufferInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListBindIndexBufferInstruction)));
	instruction->type = DrawListInstruction::TYPE_BIND_INDEX_BUFFER;
	instruction->buffer = p_buffer;
	instruction->format = p_format;
	instruction->offset = p_offset;

	if (instruction->buffer.id != 0) {
		draw_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_VERTEX_INPUT_BIT);
	}
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_bind_pipeline(RDD::PipelineID p_pipeline, BitField<RDD::PipelineStageBits> p_pipeline_stage_bits) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListBindPipelineInstruction *instruction = reinterpret_cast<DrawListBindPipelineInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListBindPipelineInstruction)));
	instruction->type = DrawListInstruction::TYPE_BIND_PIPELINE;
	instruction->pipeline = p_pipeline;
	draw_instruction_list.stages = draw_instruction_list.stages | p_pipeline_stage_bits;
	workarounds_state.bound_any_draw_list_pipeline = true;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_bind_uniform_set(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index, bool p_has_dynamic_buffers) {
	return add_draw_list_bind_uniform_sets(p_shader, VectorView(&p_uniform_set, 1), set_index, 1, p_has_dynamic_buffers);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_bind_uniform_sets(RDD::ShaderID p_shader, VectorView<RDD::UniformSetID> p_uniform_sets, uint32_t p_first_index, uint32_t p_set_count, bool p_has_dynamic_buffers) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DEV_ASSERT(p_uniform_sets.size() >= p_set_count);

	uint32_t instruction_size = sizeof(DrawListBindUniformSetsInstruction) + sizeof(RDD::UniformSetID) * p_set_count;
	DrawListBindUniformSetsInstruction *instruction = reinterpret_cast<DrawListBindUniformSetsInstruction *>(_allocate_draw_list_instruction(instruction_size));
	instruction->type = DrawListInstruction::TYPE_BIND_UNIFORM_SETS;
	instruction->shader = p_shader;
	instruction->first_set_index = p_first_index;
	instruction->set_count = p_set_count;
	instruction->dynamic_offsets_mask = p_has_dynamic_buffers ? driver->uniform_sets_get_dynamic_offsets(p_uniform_sets, p_shader, p_first_index, p_set_count) : 0u;

	for (uint32_t i = 0; i < p_set_count; i++) {
		instruction->uniform_set_ids()[i] = p_uniform_sets[i];
	}
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_bind_vertex_buffers(Span<RDD::BufferID> p_vertex_buffers, Span<uint64_t> p_vertex_buffer_offsets, bool p_has_dynamic_buffers) {
	DEV_ASSERT(p_vertex_buffers.size() == p_vertex_buffer_offsets.size());
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);

	uint32_t instruction_size = sizeof(DrawListBindVertexBuffersInstruction) + sizeof(RDD::BufferID) * p_vertex_buffers.size() + sizeof(uint64_t) * p_vertex_buffer_offsets.size();
	DrawListBindVertexBuffersInstruction *instruction = reinterpret_cast<DrawListBindVertexBuffersInstruction *>(_allocate_draw_list_instruction(instruction_size));
	instruction->type = DrawListInstruction::TYPE_BIND_VERTEX_BUFFERS;
	instruction->vertex_buffers_count = p_vertex_buffers.size();
	instruction->dynamic_offsets_mask = p_has_dynamic_buffers ? driver->buffer_get_dynamic_offsets(p_vertex_buffers) : 0u;

	RDD::BufferID *vertex_buffers = instruction->vertex_buffers();
	uint64_t *vertex_buffer_offsets = instruction->vertex_buffer_offsets();
	for (uint32_t i = 0; i < instruction->vertex_buffers_count; i++) {
		vertex_buffers[i] = p_vertex_buffers[i];
		vertex_buffer_offsets[i] = p_vertex_buffer_offsets[i];
	}

	if (instruction->vertex_buffers_count > 0) {
		draw_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_VERTEX_INPUT_BIT);
	}
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

void RenderingDeviceGraph::add_draw_list_clear_attachments(VectorView<RDD::AttachmentClear> p_attachments_clear, VectorView<Rect2i> p_attachments_clear_rect) {
	uint32_t instruction_size = sizeof(DrawListClearAttachmentsInstruction) + sizeof(RDD::AttachmentClear) * p_attachments_clear.size() + sizeof(Rect2i) * p_attachments_clear_rect.size();
	DrawListClearAttachmentsInstruction *instruction = reinterpret_cast<DrawListClearAttachmentsInstruction *>(_allocate_draw_list_instruction(instruction_size));
	instruction->type = DrawListInstruction::TYPE_CLEAR_ATTACHMENTS;
	instruction->attachments_clear_count = p_attachments_clear.size();
	instruction->attachments_clear_rect_count = p_attachments_clear_rect.size();

	RDD::AttachmentClear *attachments_clear = instruction->attachments_clear();
	Rect2i *attachments_clear_rect = instruction->attachments_clear_rect();
	for (uint32_t i = 0; i < instruction->attachments_clear_count; i++) {
		attachments_clear[i] = p_attachments_clear[i];
	}

	for (uint32_t i = 0; i < instruction->attachments_clear_rect_count; i++) {
		attachments_clear_rect[i] = p_attachments_clear_rect[i];
	}
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_draw(uint32_t p_vertex_count, uint32_t p_instance_count) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListDrawInstruction *instruction = reinterpret_cast<DrawListDrawInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListDrawInstruction)));
	instruction->type = DrawListInstruction::TYPE_DRAW;
	instruction->vertex_count = p_vertex_count;
	instruction->instance_count = p_instance_count;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_draw_indexed(uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListDrawIndexedInstruction *instruction = reinterpret_cast<DrawListDrawIndexedInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListDrawIndexedInstruction)));
	instruction->type = DrawListInstruction::TYPE_DRAW_INDEXED;
	instruction->index_count = p_index_count;
	instruction->instance_count = p_instance_count;
	instruction->first_index = p_first_index;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_draw_indirect(RDD::BufferID p_buffer, uint32_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListDrawIndirectInstruction *instruction = reinterpret_cast<DrawListDrawIndirectInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListDrawIndirectInstruction)));
	instruction->type = DrawListInstruction::TYPE_DRAW_INDIRECT;
	instruction->buffer = p_buffer;
	instruction->offset = p_offset;
	instruction->draw_count = p_draw_count;
	instruction->stride = p_stride;
	draw_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_draw_indexed_indirect(RDD::BufferID p_buffer, uint32_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListDrawIndexedIndirectInstruction *instruction = reinterpret_cast<DrawListDrawIndexedIndirectInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListDrawIndexedIndirectInstruction)));
	instruction->type = DrawListInstruction::TYPE_DRAW_INDEXED_INDIRECT;
	instruction->buffer = p_buffer;
	instruction->offset = p_offset;
	instruction->draw_count = p_draw_count;
	instruction->stride = p_stride;
	draw_instruction_list.stages.set_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT);
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

void RenderingDeviceGraph::add_draw_list_execute_commands(RDD::CommandBufferID p_command_buffer) {
	DrawListExecuteCommandsInstruction *instruction = reinterpret_cast<DrawListExecuteCommandsInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListExecuteCommandsInstruction)));
	instruction->type = DrawListInstruction::TYPE_EXECUTE_COMMANDS;
	instruction->command_buffer = p_command_buffer;
}

void RenderingDeviceGraph::add_draw_list_timestamp(RDD::QueryPoolID p_pool, uint32_t p_index) {
	auto *sample = reinterpret_cast<DrawListTimestampInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListTimestampInstruction)));
	sample->type = DrawListInstruction::TYPE_TIMESTAMP;
	sample->pool = p_pool;
	sample->index = p_index;
}

void RenderingDeviceGraph::add_draw_list_next_subpass(RDD::CommandBufferType p_command_buffer_type) {
	DrawListNextSubpassInstruction *instruction = reinterpret_cast<DrawListNextSubpassInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListNextSubpassInstruction)));
	instruction->type = DrawListInstruction::TYPE_NEXT_SUBPASS;
	instruction->command_buffer_type = p_command_buffer_type;
}

void RenderingDeviceGraph::add_draw_list_set_blend_constants(const Color &p_color) {
	DrawListSetBlendConstantsInstruction *instruction = reinterpret_cast<DrawListSetBlendConstantsInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListSetBlendConstantsInstruction)));
	instruction->type = DrawListInstruction::TYPE_SET_BLEND_CONSTANTS;
	instruction->color = p_color;
}

void RenderingDeviceGraph::add_draw_list_set_line_width(float p_width) {
	DrawListSetLineWidthInstruction *instruction = reinterpret_cast<DrawListSetLineWidthInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListSetLineWidthInstruction)));
	instruction->type = DrawListInstruction::TYPE_SET_LINE_WIDTH;
	instruction->width = p_width;
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_set_push_constant(RDD::ShaderID p_shader, const void *p_data, uint32_t p_data_size) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	uint32_t instruction_size = sizeof(DrawListSetPushConstantInstruction) + p_data_size;
	DrawListSetPushConstantInstruction *instruction = reinterpret_cast<DrawListSetPushConstantInstruction *>(_allocate_draw_list_instruction(instruction_size));
	instruction->type = DrawListInstruction::TYPE_SET_PUSH_CONSTANT;
	instruction->size = p_data_size;
	instruction->shader = p_shader;
	memcpy(instruction->data(), p_data, p_data_size);
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_set_scissor(Rect2i p_rect) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListSetScissorInstruction *instruction = reinterpret_cast<DrawListSetScissorInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListSetScissorInstruction)));
	instruction->type = DrawListInstruction::TYPE_SET_SCISSOR;
	instruction->rect = p_rect;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_set_viewport(Rect2i p_rect) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListSetViewportInstruction *instruction = reinterpret_cast<DrawListSetViewportInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListSetViewportInstruction)));
	instruction->type = DrawListInstruction::TYPE_SET_VIEWPORT;
	instruction->rect = p_rect;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_uniform_set_prepare_for_use(RDD::ShaderID p_shader, RDD::UniformSetID p_uniform_set, uint32_t set_index) {
	const uint32_t instruction_offset = GRAPH_ALIGN(draw_instruction_list.data.size());
	draw_record_offsets.insert((uint64_t(draw_instruction_list.index) << 32) | instruction_offset);
	DrawListUniformSetPrepareForUseInstruction *instruction = reinterpret_cast<DrawListUniformSetPrepareForUseInstruction *>(_allocate_draw_list_instruction(sizeof(DrawListUniformSetPrepareForUseInstruction)));
	instruction->type = DrawListInstruction::TYPE_UNIFORM_SET_PREPARE_FOR_USE;
	instruction->shader = p_shader;
	instruction->uniform_set = p_uniform_set;
	instruction->set_index = set_index;
	return { graph_instance, uint64_t(tracking_frame), 3, uint32_t(draw_instruction_list.index), instruction_offset };
}

void RenderingDeviceGraph::add_draw_list_usage(ResourceTracker *p_tracker, ResourceUsage p_usage) {
	p_tracker->reset_if_outdated(tracking_frame);

	if (p_tracker->draw_list_index != draw_instruction_list.index) {
		draw_instruction_list.command_trackers.push_back(p_tracker);
		p_tracker->draw_list_usage_index = draw_instruction_list.command_tracker_usages.size();
		draw_instruction_list.command_tracker_usages.push_back(p_usage);
		p_tracker->draw_list_index = draw_instruction_list.index;
		p_tracker->draw_list_usage = p_usage;
	} else {
		ResourceUsage &merged = draw_instruction_list.command_tracker_usages[p_tracker->draw_list_usage_index];
		_merge_list_usage(merged, p_usage);
		p_tracker->draw_list_usage = merged;
	}
}

void RenderingDeviceGraph::add_draw_list_usages(VectorView<ResourceTracker *> p_trackers, VectorView<ResourceUsage> p_usages) {
	DEV_ASSERT(p_trackers.size() == p_usages.size());

	for (uint32_t i = 0; i < p_trackers.size(); i++) {
		add_draw_list_usage(p_trackers[i], p_usages[i]);
	}
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::capture_draw_list_clear(uint32_t p_attachment) const {
	if (draw_instruction_list.index <= 0 || p_attachment >= draw_instruction_list.attachment_operations.size() || p_attachment >= draw_instruction_list.attachment_clear_values.size() || draw_instruction_list.attachment_operations[p_attachment] != ATTACHMENT_OPERATION_CLEAR) {
		return {};
	}
	return { graph_instance, uint64_t(tracking_frame), 6, uint32_t(draw_instruction_list.index), p_attachment };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_draw_list_end() {
	FramebufferCache *framebuffer_cache = draw_instruction_list.framebuffer_cache;
	int32_t command_index;
	uint32_t clear_values_size = sizeof(RDD::RenderPassClearValue) * draw_instruction_list.attachment_clear_values.size();
	uint32_t trackers_count = framebuffer_cache != nullptr ? framebuffer_cache->trackers.size() : 0;
	uint32_t trackers_and_ops_size = (sizeof(ResourceTracker *) + 2 * sizeof(RDD::AttachmentLoadOp) + 2 * sizeof(RDD::AttachmentStoreOp)) * trackers_count;
	uint32_t instruction_data_size = draw_instruction_list.data.size();
	uint32_t command_size = sizeof(RecordedDrawListCommand) + clear_values_size + trackers_and_ops_size + instruction_data_size;
	RecordedDrawListCommand *command = static_cast<RecordedDrawListCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_DRAW_LIST;
	command->list_index = uint32_t(draw_instruction_list.index);
	command->self_stages = draw_instruction_list.stages;
	command->framebuffer_cache = framebuffer_cache;
	command->render_pass = draw_instruction_list.render_pass;
	command->framebuffer = draw_instruction_list.framebuffer;
	command->instruction_data_size = instruction_data_size;
	command->command_buffer_type = RDD::COMMAND_BUFFER_TYPE_PRIMARY;
	command->region = draw_instruction_list.region;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	command->breadcrumb = draw_instruction_list.breadcrumb;
#endif
	command->split_cmd_buffer = draw_instruction_list.split_cmd_buffer;
	command->clear_values_count = draw_instruction_list.attachment_clear_values.size();
	command->trackers_count = trackers_count;

	RDD::AttachmentStoreOp attachment_store_op_dont_care = RDD::ATTACHMENT_STORE_OP_DONT_CARE;
	if (driver_workarounds.avoid_store_op_dont_care_in_draw_list_with_no_bound_pipeline && !workarounds_state.bound_any_draw_list_pipeline) {
		attachment_store_op_dont_care = RDD::ATTACHMENT_STORE_OP_STORE;
	}

	// Initialize the load and store operations to their default behaviors. The store behavior will be modified if a command depends on the result of this render pass.
	uint32_t attachment_op_count = draw_instruction_list.attachment_operations.size();
	uint32_t attachment_stencil_op_count = draw_instruction_list.attachment_stencil_operations.size();
	ResourceTracker **trackers = command->trackers();
	RDD::AttachmentLoadOp *load_ops = command->load_ops();
	RDD::AttachmentStoreOp *store_ops = command->store_ops();
	RDD::AttachmentLoadOp *stencil_load_ops = command->stencil_load_ops();
	RDD::AttachmentStoreOp *stencil_store_ops = command->stencil_store_ops();
	for (uint32_t i = 0; i < command->trackers_count; i++) {
		ResourceTracker *resource_tracker = framebuffer_cache->trackers[i];
		if (resource_tracker != nullptr) {
			bool resource_was_modified_this_frame = false;
			if (resource_tracker->is_discardable) {
				bool resource_has_parent = resource_tracker->parent != nullptr;
				ResourceTracker *search_tracker = resource_has_parent ? resource_tracker->parent : resource_tracker;
				search_tracker->reset_if_outdated(tracking_frame);
				resource_was_modified_this_frame = search_tracker->write_command_or_list_index >= 0;
			}
			if (i < command->clear_values_count && i < attachment_op_count && draw_instruction_list.attachment_operations[i] == ATTACHMENT_OPERATION_CLEAR) {
				load_ops[i] = RDD::ATTACHMENT_LOAD_OP_CLEAR;
			} else if (i < attachment_op_count && draw_instruction_list.attachment_operations[i] == ATTACHMENT_OPERATION_IGNORE) {
				load_ops[i] = RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			} else if (resource_tracker->is_discardable) {
				load_ops[i] = resource_was_modified_this_frame ? RDD::ATTACHMENT_LOAD_OP_LOAD : RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			} else {
				load_ops[i] = RDD::ATTACHMENT_LOAD_OP_LOAD;
			}

			if (i < command->clear_values_count && i < attachment_stencil_op_count && draw_instruction_list.attachment_stencil_operations[i] == ATTACHMENT_OPERATION_CLEAR) {
				stencil_load_ops[i] = RDD::ATTACHMENT_LOAD_OP_CLEAR;
			} else if (i < attachment_stencil_op_count && draw_instruction_list.attachment_stencil_operations[i] == ATTACHMENT_OPERATION_IGNORE) {
				stencil_load_ops[i] = RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			} else if (resource_tracker->is_discardable) {
				stencil_load_ops[i] = resource_was_modified_this_frame ? RDD::ATTACHMENT_LOAD_OP_LOAD : RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			} else {
				stencil_load_ops[i] = RDD::ATTACHMENT_LOAD_OP_LOAD;
			}

			store_ops[i] = resource_tracker->is_discardable ? attachment_store_op_dont_care : RDD::ATTACHMENT_STORE_OP_STORE;
			stencil_store_ops[i] = resource_tracker->is_discardable ? attachment_store_op_dont_care : RDD::ATTACHMENT_STORE_OP_STORE;
		} else {
			load_ops[i] = RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			store_ops[i] = RDD::ATTACHMENT_STORE_OP_DONT_CARE;
			stencil_load_ops[i] = RDD::ATTACHMENT_LOAD_OP_DONT_CARE;
			stencil_store_ops[i] = RDD::ATTACHMENT_STORE_OP_DONT_CARE;
		}

		trackers[i] = resource_tracker;
	}

	RDD::RenderPassClearValue *clear_values = command->clear_values();
	for (uint32_t i = 0; i < command->clear_values_count; i++) {
		clear_values[i] = draw_instruction_list.attachment_clear_values[i];
	}

	if (instruction_data_size != 0) {
		memcpy(command->instruction_data(), draw_instruction_list.data.ptr(), instruction_data_size);
	}
	_add_command_to_graph(draw_instruction_list.command_trackers.ptr(), draw_instruction_list.command_tracker_usages.ptr(), draw_instruction_list.command_trackers.size(), command_index, command);
	const uint32_t list_idx = uint32_t(draw_instruction_list.index);
	if (list_idx >= draw_list_command_indices.size()) {
		const uint32_t prev_size = draw_list_command_indices.size();
		draw_list_command_indices.resize(list_idx + 1u);
		for (uint32_t k = prev_size; k < list_idx; ++k) {
			draw_list_command_indices[k] = UINT32_MAX;
		}
	}
	draw_list_command_indices[list_idx] = uint32_t(command_index);
	return { graph_instance, uint64_t(tracking_frame), 7, uint32_t(command_index), 0 };
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_texture_clear_color(RDD::TextureID p_dst, ResourceTracker *p_dst_tracker, const Color &p_color, const RDD::TextureSubresourceRange &p_range) {
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	RecordedTextureClearColorCommand *command = static_cast<RecordedTextureClearColorCommand *>(_allocate_command(sizeof(RecordedTextureClearColorCommand), command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_CLEAR_COLOR;
	command->texture = p_dst;
	command->color = p_color;
	command->range = p_range;

	ResourceUsage usage;
	if (driver_clears_with_copy_engine) {
		command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
		usage = RESOURCE_USAGE_COPY_TO;
	} else {
		// If the driver is uncapable of using the copy engine for clearing the image (e.g. D3D12), we must either transition the
		// resource to a render target or a storage image as that's the only two ways it can perform the operation.
		if (p_dst_tracker->texture_usage & RDD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT) {
			command->self_stages = RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			usage = RESOURCE_USAGE_ATTACHMENT_COLOR_READ_WRITE;
		} else {
			command->self_stages = RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT;
			usage = RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE;
		}
	}

	_add_command_to_graph(&p_dst_tracker, &usage, 1, command_index, command);
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

void RenderingDeviceGraph::add_texture_clear_depth_stencil(RDD::TextureID p_dst, ResourceTracker *p_dst_tracker, float p_depth, uint8_t p_stencil, const RDD::TextureSubresourceRange &p_range) {
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	RecordedTextureClearDepthStencilCommand *command = static_cast<RecordedTextureClearDepthStencilCommand *>(_allocate_command(sizeof(RecordedTextureClearDepthStencilCommand), command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_CLEAR_DEPTH_STENCIL;
	command->texture = p_dst;
	command->depth = p_depth;
	command->stencil = p_stencil;
	command->range = p_range;

	ResourceUsage usage;
	if (driver_clears_with_copy_engine) {
		command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
		usage = RESOURCE_USAGE_COPY_TO;
	} else {
		// If the driver is uncapable of using the copy engine for clearing the image (e.g. D3D12), we must transition the
		// resource to a depth stencil as that's the only way it can perform the operation.
		command->self_stages = RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		usage = RESOURCE_USAGE_ATTACHMENT_DEPTH_STENCIL_READ_WRITE;
	}

	_add_command_to_graph(&p_dst_tracker, &usage, 1, command_index, command);
}

void RenderingDeviceGraph::add_texture_copy(RDD::TextureID p_src, ResourceTracker *p_src_tracker, RDD::TextureID p_dst, ResourceTracker *p_dst_tracker, VectorView<RDD::TextureCopyRegion> p_texture_copy_regions) {
	DEV_ASSERT(p_src_tracker != nullptr);
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	uint64_t command_size = sizeof(RecordedTextureCopyCommand) + p_texture_copy_regions.size() * sizeof(RDD::TextureCopyRegion);
	RecordedTextureCopyCommand *command = static_cast<RecordedTextureCopyCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_COPY;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->from_texture = p_src;
	command->to_texture = p_dst;
	command->texture_copy_regions_count = p_texture_copy_regions.size();

	RDD::TextureCopyRegion *texture_copy_regions = command->texture_copy_regions();
	for (uint32_t i = 0; i < command->texture_copy_regions_count; i++) {
		texture_copy_regions[i] = p_texture_copy_regions[i];
	}

	ResourceTracker *trackers[2] = { p_dst_tracker, p_src_tracker };
	ResourceUsage usages[2] = { RESOURCE_USAGE_COPY_TO, RESOURCE_USAGE_COPY_FROM };
	_add_command_to_graph(trackers, usages, 2, command_index, command);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_texture_get_data(RDD::TextureID p_src, ResourceTracker *p_src_tracker, RDD::BufferID p_dst, VectorView<RDD::BufferTextureCopyRegion> p_buffer_texture_copy_regions, ResourceTracker *p_dst_tracker) {
	DEV_ASSERT(p_src_tracker != nullptr);

	int32_t command_index;
	uint64_t command_size = sizeof(RecordedTextureGetDataCommand) + p_buffer_texture_copy_regions.size() * sizeof(RDD::BufferTextureCopyRegion);
	RecordedTextureGetDataCommand *command = static_cast<RecordedTextureGetDataCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_GET_DATA;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->from_texture = p_src;
	command->to_buffer = p_dst;
	command->buffer_texture_copy_regions_count = p_buffer_texture_copy_regions.size();

	RDD::BufferTextureCopyRegion *buffer_texture_copy_regions = command->buffer_texture_copy_regions();
	for (uint32_t i = 0; i < command->buffer_texture_copy_regions_count; i++) {
		buffer_texture_copy_regions[i] = p_buffer_texture_copy_regions[i];
	}

	if (p_dst_tracker != nullptr) {
		// Add the optional destination tracker if it was provided.
		ResourceTracker *trackers[2] = { p_dst_tracker, p_src_tracker };
		ResourceUsage usages[2] = { RESOURCE_USAGE_COPY_TO, RESOURCE_USAGE_COPY_FROM };
		_add_command_to_graph(trackers, usages, 2, command_index, command);
	} else {
		ResourceUsage usage = RESOURCE_USAGE_COPY_FROM;
		_add_command_to_graph(&p_src_tracker, &usage, 1, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

void RenderingDeviceGraph::add_texture_resolve(RDD::TextureID p_src, ResourceTracker *p_src_tracker, RDD::TextureID p_dst, ResourceTracker *p_dst_tracker, uint32_t p_src_layer, uint32_t p_src_mipmap, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	DEV_ASSERT(p_src_tracker != nullptr);
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	RecordedTextureResolveCommand *command = static_cast<RecordedTextureResolveCommand *>(_allocate_command(sizeof(RecordedTextureResolveCommand), command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_RESOLVE;
	command->self_stages = RDD::PIPELINE_STAGE_RESOLVE_BIT;
	command->from_texture = p_src;
	command->to_texture = p_dst;
	command->src_layer = p_src_layer;
	command->src_mipmap = p_src_mipmap;
	command->dst_layer = p_dst_layer;
	command->dst_mipmap = p_dst_mipmap;

	ResourceTracker *trackers[2] = { p_dst_tracker, p_src_tracker };
	ResourceUsage usages[2] = { RESOURCE_USAGE_RESOLVE_TO, RESOURCE_USAGE_RESOLVE_FROM };
	_add_command_to_graph(trackers, usages, 2, command_index, command);
}

RenderingDeviceGraph::RecordHandle RenderingDeviceGraph::add_texture_update(RDD::TextureID p_dst, ResourceTracker *p_dst_tracker, VectorView<RecordedBufferToTextureCopy> p_buffer_copies, VectorView<ResourceTracker *> p_buffer_trackers) {
	DEV_ASSERT(p_dst_tracker != nullptr);

	int32_t command_index;
	uint64_t command_size = sizeof(RecordedTextureUpdateCommand) + p_buffer_copies.size() * sizeof(RecordedBufferToTextureCopy);
	RecordedTextureUpdateCommand *command = static_cast<RecordedTextureUpdateCommand *>(_allocate_command(command_size, command_index));
	command->type = RecordedCommand::TYPE_TEXTURE_UPDATE;
	command->self_stages = RDD::PIPELINE_STAGE_COPY_BIT;
	command->to_texture = p_dst;
	command->buffer_to_texture_copies_count = p_buffer_copies.size();

	RecordedBufferToTextureCopy *buffer_to_texture_copies = command->buffer_to_texture_copies();
	for (uint32_t i = 0; i < command->buffer_to_texture_copies_count; i++) {
		buffer_to_texture_copies[i] = p_buffer_copies[i];
	}

	if (p_buffer_trackers.size() > 0) {
		// Add the optional buffer trackers if they were provided.
		thread_local LocalVector<ResourceTracker *> trackers;
		thread_local LocalVector<ResourceUsage> usages;
		trackers.clear();
		usages.clear();
		for (uint32_t i = 0; i < p_buffer_trackers.size(); i++) {
			trackers.push_back(p_buffer_trackers[i]);
			usages.push_back(RESOURCE_USAGE_COPY_FROM);
		}

		trackers.push_back(p_dst_tracker);
		usages.push_back(RESOURCE_USAGE_COPY_TO);

		_add_command_to_graph(trackers.ptr(), usages.ptr(), trackers.size(), command_index, command);
	} else {
		ResourceUsage usage = RESOURCE_USAGE_COPY_TO;
		_add_command_to_graph(&p_dst_tracker, &usage, 1, command_index, command);
	}
	return { graph_instance, uint64_t(tracking_frame), 1, uint32_t(command_index), 0 };
}

void RenderingDeviceGraph::add_capture_timestamp(RDD::QueryPoolID p_query_pool, uint32_t p_index) {
	int32_t command_index;
	RecordedCaptureTimestampCommand *command = static_cast<RecordedCaptureTimestampCommand *>(_allocate_command(sizeof(RecordedCaptureTimestampCommand), command_index));
	command->type = RecordedCommand::TYPE_CAPTURE_TIMESTAMP;
	command->self_stages = 0;
	command->pool = p_query_pool;
	command->index = p_index;
	_add_command_to_graph(nullptr, nullptr, 0, command_index, command);
}

void RenderingDeviceGraph::add_synchronization() {
	// Synchronization is only acknowledged if commands have been recorded on the graph already.
	if (command_count > 0) {
		command_synchronization_pending = true;
	}
}

void RenderingDeviceGraph::discard_resource_tracker(ResourceTracker *p_tracker) {
	if (p_tracker == nullptr) {
		return;
	}
	ResourceTracker *child = p_tracker->dirty_shared_list;
	while (child != nullptr) {
		ResourceTracker *next = child->next_shared;
		child->in_parent_dirty_list = false;
		child->next_shared = nullptr;
		child->usage = RESOURCE_USAGE_NONE;
		child->usage_access.clear();
		child = next;
	}
	p_tracker->dirty_shared_list = nullptr;
	p_tracker->usage = RESOURCE_USAGE_NONE;
	p_tracker->usage_access.clear();
}

void RenderingDeviceGraph::begin_label(const Span<char> &p_label_name, const Color &p_color) {
	uint32_t command_label_offset = command_label_chars.size();
	int command_label_size = p_label_name.size();
	command_label_chars.resize(command_label_offset + command_label_size + 1);
	memcpy(&command_label_chars[command_label_offset], p_label_name.ptr(), command_label_size);
	command_label_chars[command_label_offset + command_label_size] = '\0';
	command_label_colors.push_back(p_color);
	command_label_offsets.push_back(command_label_offset);
	command_label_index = command_label_count;
	command_label_count++;
}

void RenderingDeviceGraph::end_label() {
	command_label_index = -1;
}

void RenderingDeviceGraph::end(bool p_reorder_commands, bool p_full_barriers, RDD::CommandBufferID &r_command_buffer, CommandBufferPool &r_command_buffer_pool) {
	graph_end_called = true;
	if (command_count == 0 || !primary_command_buffer_begun) {
		// No commands have been logged, do nothing.
		return;
	}

	thread_local LocalVector<RecordedCommandSort> commands_sorted;
	if (p_reorder_commands) {
		thread_local LocalVector<int64_t> command_stack;
		thread_local LocalVector<int32_t> sorted_command_indices;
		thread_local LocalVector<uint32_t> command_degrees;
		int32_t adjacency_list_index = 0;
		int32_t command_index;

		// Count all the incoming connections to every node by traversing their adjacency list.
		command_degrees.resize(command_count);
		memset(command_degrees.ptr(), 0, sizeof(uint32_t) * command_degrees.size());
		for (uint32_t i = 0; i < command_count; i++) {
			const RecordedCommand &recorded_command = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[i]]);
			adjacency_list_index = recorded_command.adjacent_command_list_index;
			while (adjacency_list_index >= 0) {
				const RecordedCommandListNode &command_list_node = command_list_nodes[adjacency_list_index];
				DEV_ASSERT((command_list_node.command_index != int32_t(i)) && "Command can't have itself as a dependency.");
				command_degrees[command_list_node.command_index] += 1;
				adjacency_list_index = command_list_node.next_list_index;
			}
		}

		// Batch buffer, texture, draw lists and compute operations together.
		const uint32_t PriorityTable[] = {
			0, // TYPE_NONE
			6, // TYPE_BOTTOM_LEVEL_ACCELERATION_STRUCTURE_BUILD
			6, // TYPE_TOP_LEVEL_ACCELERATION_STRUCTURE_BUILD
			1, // TYPE_BUFFER_CLEAR
			1, // TYPE_BUFFER_CLEAR_BATCH
			1, // TYPE_BUFFER_COPY
			1, // TYPE_BUFFER_GET_DATA
			1, // TYPE_BUFFER_UPDATE
			1, // TYPE_BUFFER_GET_DATA_BATCH
			1, // TYPE_BUFFER_UPDATE_BATCH
			4, // TYPE_COMPUTE_LIST
			7, // TYPE_RAYTRACING_LIST
			3, // TYPE_DRAW_LIST
			2, // TYPE_TEXTURE_CLEAR_COLOR
			2, // TYPE_TEXTURE_CLEAR_DEPTH_STENCIL
			2, // TYPE_TEXTURE_COPY
			2, // TYPE_TEXTURE_GET_DATA
			2, // TYPE_TEXTURE_RESOLVE
			2, // TYPE_TEXTURE_UPDATE
			2, // TYPE_CAPTURE_TIMESTAMP
			5, // TYPE_DRIVER_CALLBACK
			1, // TYPE_WAVE_STATUS_GATHER
		};
		static_assert(std_size(PriorityTable) == RecordedCommand::TYPE_MAX, "PriorityTable must have one entry per RecordedCommand::Type");

		commands_sorted.clear();
		commands_sorted.resize(command_count);

		if (driver_coalesce_compute_passes && !p_full_barriers && command_label_count == 0 &&
				!driver_workarounds.avoid_compute_after_draw && !driver_workarounds.avoid_draw_after_compute) {
			// Schedule ready compute lists into pure-compute levels so independent
			// graphics/resolve chains (e.g. offscreen UI) cannot interleave with
			// compute chains and break Metal/Vulkan compute-pass coalescing.
			thread_local LocalVector<int32_t> ready_compute;
			thread_local LocalVector<int32_t> ready_other;
			thread_local LocalVector<int32_t> level_batch;
			ready_compute.clear();
			ready_other.clear();
			for (uint32_t i = 0; i < command_count; i++) {
				if (command_degrees[i] == 0) {
					const RecordedCommand &cmd = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[i]]);
					if (cmd.type == RecordedCommand::TYPE_COMPUTE_LIST) {
						ready_compute.push_back(i);
					} else {
						ready_other.push_back(i);
					}
				}
			}

			uint32_t assigned_level = 0;
#ifdef DEV_ENABLED
			uint32_t emitted_count = 0;
#endif
			while (!ready_compute.is_empty() || !ready_other.is_empty()) {
				level_batch.clear();
				if (!ready_compute.is_empty()) {
					level_batch.resize(ready_compute.size());
					memcpy(level_batch.ptr(), ready_compute.ptr(), ready_compute.size() * sizeof(int32_t));
					ready_compute.clear();
				} else {
					level_batch.resize(ready_other.size());
					memcpy(level_batch.ptr(), ready_other.ptr(), ready_other.size() * sizeof(int32_t));
					ready_other.clear();
				}

				for (uint32_t b = 0; b < level_batch.size(); b++) {
					const int32_t cmd_idx = level_batch[b];
					const RecordedCommand &recorded_command = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[cmd_idx]]);
					commands_sorted[cmd_idx].index = cmd_idx;
					commands_sorted[cmd_idx].level = assigned_level;
					commands_sorted[cmd_idx].priority = PriorityTable[recorded_command.type];
#ifdef DEV_ENABLED
					emitted_count++;
#endif

					adjacency_list_index = recorded_command.adjacent_command_list_index;
					while (adjacency_list_index >= 0) {
						const RecordedCommandListNode &command_list_node = command_list_nodes[adjacency_list_index];
						uint32_t &command_degree = command_degrees[command_list_node.command_index];
						DEV_ASSERT(command_degree > 0);
						command_degree--;
						if (command_degree == 0) {
							const RecordedCommand &adj_cmd = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[command_list_node.command_index]]);
							if (adj_cmd.type == RecordedCommand::TYPE_COMPUTE_LIST) {
								ready_compute.push_back(command_list_node.command_index);
							} else {
								ready_other.push_back(command_list_node.command_index);
							}
						}
						adjacency_list_index = command_list_node.next_list_index;
					}
				}
				assigned_level++;
			}
			DEV_ASSERT(emitted_count == command_count);
		} else {
			// Push to the stack all nodes that have no incoming connections.
			command_stack.clear();
			for (uint32_t i = 0; i < command_count; i++) {
				if (command_degrees[i] == 0) {
					command_stack.push_back(i);
				}
			}

			sorted_command_indices.clear();
			while (!command_stack.is_empty()) {
				// Pop command from the stack.
				command_index = command_stack[command_stack.size() - 1];
				command_stack.resize(command_stack.size() - 1);

				// Add it to the sorted commands.
				sorted_command_indices.push_back(command_index);

				// Search for its adjacents and lower their degree for every visit. If the degree reaches zero, we push the command to the stack.
				const uint32_t command_data_offset = command_data_offsets[command_index];
				const RecordedCommand &recorded_command = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offset]);
				adjacency_list_index = recorded_command.adjacent_command_list_index;
				while (adjacency_list_index >= 0) {
					const RecordedCommandListNode &command_list_node = command_list_nodes[adjacency_list_index];
					uint32_t &command_degree = command_degrees[command_list_node.command_index];
					DEV_ASSERT(command_degree > 0);
					command_degree--;
					if (command_degree == 0) {
						command_stack.push_back(command_list_node.command_index);
					}

					adjacency_list_index = command_list_node.next_list_index;
				}
			}

			for (uint32_t i = 0; i < command_count; i++) {
				const int32_t sorted_command_index = sorted_command_indices[i];
				const uint32_t command_data_offset = command_data_offsets[sorted_command_index];
				const RecordedCommand recorded_command = *reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offset]);
				const uint32_t next_command_level = commands_sorted[sorted_command_index].level + 1;
				adjacency_list_index = recorded_command.adjacent_command_list_index;
				while (adjacency_list_index >= 0) {
					const RecordedCommandListNode &command_list_node = command_list_nodes[adjacency_list_index];
					uint32_t &adjacent_command_level = commands_sorted[command_list_node.command_index].level;
					if (adjacent_command_level < next_command_level) {
						adjacent_command_level = next_command_level;
					}

					adjacency_list_index = command_list_node.next_list_index;
				}

				commands_sorted[sorted_command_index].index = sorted_command_index;
				commands_sorted[sorted_command_index].priority = PriorityTable[recorded_command.type];
			}
		}
	} else {
		commands_sorted.clear();
		commands_sorted.resize(command_count);

		for (uint32_t i = 0; i < command_count; i++) {
			commands_sorted[i].index = i;
		}
	}

	_wait_for_secondary_command_buffer_tasks();

	if (command_count > 0) {
		int32_t current_label_index = -1;
		int32_t current_label_level = -1;
		_run_label_command_change(r_command_buffer, -1, -1, true, true, nullptr, 0, current_label_index, current_label_level);

		workarounds_state.cb_has_buffer_readback = false;
		workarounds_state.cb_barrier_count = 0;
		workarounds_state.cb_compute_dispatch_count = 0;
		if (driver_workarounds.avoid_compute_after_draw) {
			// Reset the state of the workaround.
			workarounds_state.draw_list_found = false;
		}
		if (driver_workarounds.avoid_draw_after_compute) {
			workarounds_state.compute_list_found = false;
		}

#if PRINT_DRAW_LIST_STATS
		draw_list_total_size = 0;
#endif

		if (p_reorder_commands) {
#if PRINT_RENDER_GRAPH
			print_line("BEFORE SORT");
			_print_render_commands(commands_sorted.ptr(), command_count);
#endif

			commands_sorted.sort();

#if PRINT_RENDER_GRAPH
			print_line("AFTER SORT");
			_print_render_commands(commands_sorted.ptr(), command_count);
#endif

#if PRINT_COMMAND_RECORDING
			print_line(vformat("Recording %d commands", command_count));
#endif

			uint32_t boosted_priority = 0;
			bool compute_pass_open = false;
#if PRINT_RENDER_GRAPH
			uint32_t last_level = 0;
#endif
			for (uint32_t level_start = 0; level_start < command_count;) {
				const uint32_t current_level = commands_sorted[level_start].level;
#if PRINT_RENDER_GRAPH
				last_level = current_level;
#endif
				uint32_t level_end = level_start + 1;
				while (level_end < command_count && commands_sorted[level_end].level == current_level) {
					level_end++;
				}
				RecordedCommandSort *level_command_ptr = &commands_sorted[level_start];
				const uint32_t level_command_count = level_end - level_start;
				_boost_priority_for_render_commands(level_command_ptr, level_command_count, boosted_priority);

				if (_cb_exceeds_compute_budget() ||
						(_should_split_compute_before_graphics() && _level_has_draw_list(level_command_ptr, level_command_count))) {
					const bool had_open_group = compute_pass_open;
					if (!_split_command_buffer(r_command_buffer, r_command_buffer_pool, current_label_index, current_label_level, compute_pass_open, had_open_group)) {
						break;
					}
				}

				const bool coalesced_from_prev = compute_pass_open;
				if (coalesced_from_prev) {
					bool level_needs_draw_indirect = false;
					for (uint32_t ci = 0; ci < level_command_count; ++ci) {
						const RecordedCommand *cmd = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[level_command_ptr[ci].index]]);
						if (cmd->self_stages.has_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT) ||
								cmd->memory_barrier.dst_access.has_flag(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT)) {
							level_needs_draw_indirect = true;
							break;
						}
					}
					if (level_needs_draw_indirect) {
						driver->command_compute_memory_barrier(r_command_buffer);
					} else {
						// Narrow compute-to-compute barrier when no command in the upcoming coalesced
						// level reads indirect dispatch arguments: omits DRAW_INDIRECT_BIT /
						// INDIRECT_COMMAND_READ_BIT to avoid Qualcomm Adreno CP sync stalls while
						// preserving full compute shader write-to-read/write visibility.
						driver->command_compute_memory_barrier_compute_only(r_command_buffer);
					}
					++workarounds_state.cb_barrier_count;
				} else {
					_group_barriers_for_render_commands(r_command_buffer, level_command_ptr, level_command_count, p_full_barriers);
				}

				bool keep_open_for_next = false;
				if (driver_coalesce_compute_passes && !p_full_barriers && command_label_count == 0 &&
						level_end < command_count &&
						!(driver_workarounds.avoid_compute_after_draw && workarounds_state.draw_list_found) &&
						_level_is_all_compute_lists(level_command_ptr, level_command_count)) {
					const uint32_t next_level = commands_sorted[level_end].level;
					uint32_t next_end = level_end + 1;
					while (next_end < command_count && commands_sorted[next_end].level == next_level) {
						next_end++;
					}
					keep_open_for_next = _can_coalesce_next_compute_level(&commands_sorted[level_end], next_end - level_end);
				}

				_run_render_commands(current_level, level_command_ptr, level_command_count, r_command_buffer, r_command_buffer_pool, current_label_index, current_label_level, compute_pass_open, keep_open_for_next, coalesced_from_prev);
				if (command_buffer_begin_failed) {
					if (compute_pass_open) {
						driver->command_end_compute_pass(r_command_buffer);
						compute_pass_open = false;
					}
					break;
				}
				level_start = level_end;
			}
			if (compute_pass_open) {
				driver->command_end_compute_pass(r_command_buffer);
				driver->command_group_end(r_command_buffer);
				compute_pass_open = false;
			}

#if PRINT_RENDER_GRAPH
			print_line("COMMANDS", command_count, "LEVELS", last_level + 1);
#endif
		} else {
			bool compute_pass_open = false;
			for (uint32_t i = 0; i < command_count; i++) {
				if (command_buffer_begin_failed) {
					break;
				}
				const RecordedCommand *cmd = reinterpret_cast<const RecordedCommand *>(&command_data[command_data_offsets[commands_sorted[i].index]]);
				if (_cb_exceeds_compute_budget() ||
						(cmd->type == RecordedCommand::TYPE_DRAW_LIST && _should_split_compute_before_graphics())) {
					if (!_split_command_buffer(r_command_buffer, r_command_buffer_pool, current_label_index, current_label_level, compute_pass_open, false)) {
						break;
					}
				}
				_group_barriers_for_render_commands(r_command_buffer, &commands_sorted[i], 1, p_full_barriers);
				_run_render_commands(i, &commands_sorted[i], 1, r_command_buffer, r_command_buffer_pool, current_label_index, current_label_level, compute_pass_open, false, false);
			}
		}

		if (!command_buffer_begin_failed) {
			_run_label_command_change(r_command_buffer, -1, -1, false, false, nullptr, 0, current_label_index, current_label_level);
		}

#if PRINT_DRAW_LIST_STATS
		print_line(vformat("Draw list %d bytes", draw_list_total_size));
#endif
#if PRINT_COMMAND_RECORDING
		print_line(vformat("Recorded %d commands", command_count));
#endif
	}

	// Advance the frame counter. It's not necessary to do this if no commands are recorded because that means no secondary command buffers were used.
	frame = (frame + 1) % frames.size();
}

#if PRINT_RESOURCE_TRACKER_TOTAL
static uint32_t resource_tracker_total = 0;
#endif

RenderingDeviceGraph::ResourceTracker *RenderingDeviceGraph::resource_tracker_create() {
#if PRINT_RESOURCE_TRACKER_TOTAL
	print_line("Resource trackers:", ++resource_tracker_total);
#endif
	return memnew(ResourceTracker);
}

void RenderingDeviceGraph::resource_tracker_free(ResourceTracker *p_tracker) {
	if (p_tracker == nullptr) {
		return;
	}

	if (p_tracker->in_parent_dirty_list) {
		// Delete the tracker from the parent's dirty linked list.
		if (p_tracker->parent->dirty_shared_list == p_tracker) {
			p_tracker->parent->dirty_shared_list = p_tracker->next_shared;
		} else {
			ResourceTracker *node = p_tracker->parent->dirty_shared_list;
			while (node != nullptr) {
				if (node->next_shared == p_tracker) {
					node->next_shared = p_tracker->next_shared;
					node = nullptr;
				} else {
					node = node->next_shared;
				}
			}
		}
	}

	memdelete(p_tracker);

#if PRINT_RESOURCE_TRACKER_TOTAL
	print_line("Resource trackers:", --resource_tracker_total);
#endif
}

RenderingDeviceGraph::FramebufferCache *RenderingDeviceGraph::framebuffer_cache_create() {
	return memnew(FramebufferCache);
}

void RenderingDeviceGraph::framebuffer_cache_free(RDD *p_driver, FramebufferCache *p_cache) {
	DEV_ASSERT(p_driver != nullptr);

	if (p_cache == nullptr) {
		return;
	}

	for (KeyValue<FramebufferStorageKey, FramebufferStorage> &E : p_cache->storage_map) {
		if (E.value.framebuffer.id) {
			p_driver->framebuffer_free(E.value.framebuffer);
		}
		if (E.value.render_pass.id) {
			p_driver->render_pass_free(E.value.render_pass);
		}
	}

	memdelete(p_cache);
}
