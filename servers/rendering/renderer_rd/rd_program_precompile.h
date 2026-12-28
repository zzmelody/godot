/**************************************************************************/
/*  rd_program_precompile.h                                               */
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

#include "servers/rendering/renderer_rd/pipeline_hash_map_rd.h"
#include "servers/rendering/rendering_device_binds.h"

// One immutable source program and its device-specific pipelines. Only the
// owning renderer consumes RIDs. Tasks never call back into the extension.
class RDProgramPrecompile : public RefCounted {
	GDCLASS(RDProgramPrecompile, RefCounted);

	struct Pipeline {
		uint32_t id = 0;
		RD::FramebufferFormatID format = RD::INVALID_FORMAT_ID;
		uint32_t pass = 0;
		RD::PipelineRasterizationState raster;
		RD::PipelineMultisampleState multisample;
		RD::PipelineDepthStencilState depth;
		RD::PipelineColorBlendState blend;
		Vector<RD::PipelineSpecializationConstant> constants;
		uint32_t hash() const { return id; }
	};

	RD *device = nullptr;
	friend class RenderingDevice;
	static Pipeline snapshot(const Ref<RDPipelineRasterizationState> &p_rasterization_state, const Ref<RDPipelineMultisampleState> &p_multisample_state, const Ref<RDPipelineDepthStencilState> &p_depth_stencil_state, const Ref<RDPipelineColorBlendState> &p_blend_state, const TypedArray<RDPipelineSpecializationConstant> &p_specialization_constants);
	RID shader;
	String source;
	String fragment;
	String name;
	String error;
	bool compute = false;
	WorkerThreadPool::TaskID shader_task = WorkerThreadPool::INVALID_TASK_ID;
	PipelineHashMapRD<Pipeline, RDProgramPrecompile, void (RDProgramPrecompile::*)(Pipeline)> pipelines;
	uint32_t last_pipeline = 0;

	void compile_shader();
	void create_pipeline(Pipeline p_key);
	void join_shader();

protected:
	static void _bind_methods();

public:
	// Start before the first render pass. A missing fragment denotes compute.
	bool start(const String &p_source, const String &p_fragment, const String &p_name);
	bool is_ready();
	RID get_shader();
	String get_compile_error();
	uint32_t queue_triangles(int64_t p_format, int32_t p_pass, const Ref<RDPipelineRasterizationState> &p_raster,
			const Ref<RDPipelineMultisampleState> &p_ms, const Ref<RDPipelineDepthStencilState> &p_depth,
			const Ref<RDPipelineColorBlendState> &p_blend, const TypedArray<RDPipelineSpecializationConstant> &p_constants);
	RID get_pipeline(uint32_t p_id);
	~RDProgramPrecompile();
};
