/**************************************************************************/
/*  render_ange_unified.cpp                                               */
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

#include "render_ange_unified.h"

#include "core/config/project_settings.h"
#include "core/extension/gdextension_scene_late_depth.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/ange_unified/water_absorption_lut.h"
#include "servers/rendering/renderer_rd/effects/exposure_histogram.h"
#include "servers/rendering/renderer_rd/effects/postfx_tier.h"
#include "servers/rendering/renderer_rd/effects/separate_translucency.h"
#include "servers/rendering/renderer_rd/environment/hemioct_cloud_cache.h"
#include "servers/rendering/renderer_rd/environment/physical_sky_view.h"
#include "servers/rendering/renderer_rd/forward_mobile/flora_tile_vis.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/height_capture_checked_sink.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_collision_scene_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/storage/environment_storage.h"
#include "servers/rendering/storage/ltc_lut.gen.h"
#include "servers/rendering/storage/utilities.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep

#include <algorithm>
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
#include "modules/texture_streaming/texture_streaming.h"
#endif

#if defined(__ANDROID__)
#include <android/trace.h>
#include <cstdio>
namespace {
// QA only. Query completed frame slots. No GPU sync or timestamps inside the tile pass.
struct RRAtlasTrace {
 RD *rd;
 bool active = false;
 bool original = false;
 unsigned slot = 0;
 unsigned queued = 0;
 unsigned issued = 0;
 unsigned variant = ~0u;
 unsigned signature = 0;
 unsigned features = 0;
 unsigned layout = 0;
 unsigned spec0 = 0;
 unsigned spec1 = 0;
 explicit RRAtlasTrace(RD *p_rd, bool disabled) : rd(p_rd) {
  if (disabled || !ATrace_isEnabled()) {
   return;
  }
  static thread_local uint64_t last_slot = ~uint64_t(0);
  static thread_local unsigned serial = 0;
  const uint64_t frame = rd->get_captured_timestamps_frame();
  if (frame != last_slot) {
   last_slot = frame;
   const unsigned count = rd->get_captured_timestamps_count();
   for (unsigned i = 0; i < count; ++i) {
    const String name = rd->get_captured_timestamp_name(i);
    if (!name.begins_with("D26S/")) {
     continue;
    }
    char label[124];
    int n = std::snprintf(label, sizeof(label), "D26S %llu %u %llu %llu %s",
       static_cast<unsigned long long>(frame), i,
       static_cast<unsigned long long>(rd->get_captured_timestamp_gpu_time(i)),
       static_cast<unsigned long long>(rd->get_captured_timestamp_cpu_time(i)),
       name.utf8().get_data());
    if (n > 0 && static_cast<size_t>(n) < sizeof(label)) {
     ATrace_beginSection(label);
     ATrace_endSection();
    }
   }
  }
  active = true;
  slot = serial++;
  original = ((0xf00f0ff0u >> (slot & 31u)) & 1u) == 0u;
  ATrace_beginSection(original ? "D26SIssueA" : "D26SIssueB");
  ATrace_endSection();
  char start[32];
  std::snprintf(start, sizeof(start), "D26S/%c/%u", original ? 'A' : 'B', slot);
  rd->capture_timestamp(start);
 }
 void finish() const {
  if (active) {
   char meta[100];
   std::snprintf(meta, sizeof(meta), "Atlas26 %u %u %u %u %u %u", slot, variant, features, spec0, spec1, layout);
   ATrace_beginSection(meta);
   ATrace_endSection();
   char end[64];
   std::snprintf(end, sizeof(end), "D26S/E/%u/%u/%u/%u/%08x", slot, queued, issued, variant, signature);
   rd->capture_timestamp(end);
  }
 }
};
} // namespace
#endif

using namespace RendererSceneRenderImplementation;

RendererRD::ForwardID RenderAngeUnified::ForwardIDStorageUnified::allocate_forward_id(RendererRD::ForwardIDType p_type) {
	int32_t index = -1;
	for (uint32_t i = 0; i < forward_id_allocators[p_type].allocations.size(); i++) {
		if (!forward_id_allocators[p_type].allocations[i]) {
			index = i;
			break;
		}
	}
	if (index == -1) {
		index = forward_id_allocators[p_type].allocations.size();
		forward_id_allocators[p_type].allocations.push_back(true);
		forward_id_allocators[p_type].map.push_back(0xFFFFFFFFu);
		forward_id_allocators[p_type].last_pass.push_back(0);
	} else {
		forward_id_allocators[p_type].allocations[index] = true;
	}
	return index;
}

void RenderAngeUnified::ForwardIDStorageUnified::free_forward_id(RendererRD::ForwardIDType p_type, RendererRD::ForwardID p_id) {
	ERR_FAIL_INDEX(p_id, (RendererRD::ForwardID)forward_id_allocators[p_type].allocations.size());
	forward_id_allocators[p_type].allocations[p_id] = false;
}

void RenderAngeUnified::ForwardIDStorageUnified::map_forward_id(RendererRD::ForwardIDType p_type, RendererRD::ForwardID p_id, uint32_t p_index, uint64_t p_last_pass) {
	forward_id_allocators[p_type].map[p_id] = p_index;
	// A second camera in the same frame can replace the entire light buffer.
	const bool local = p_type == RendererRD::FORWARD_ID_TYPE_OMNI_LIGHT || p_type == RendererRD::FORWARD_ID_TYPE_SPOT_LIGHT || p_type == RendererRD::FORWARD_ID_TYPE_AREA_LIGHT;
	forward_id_allocators[p_type].last_pass[p_id] = local ? light_pass : p_last_pass;
}

void RenderAngeUnified::fill_push_constant_instance_indices(SceneState::InstanceData *p_instance_data, const GeometryInstanceSurfaceDataCache *p_surface, RenderElementInfo &r_info, uint64_t p_current_frame, bool p_gbuffer_only) {
	const GeometryInstanceAngeUnified *p_instance = p_surface->owner;
	const bool filter_lights = !p_surface->shader->uses_custom_light && !p_surface->shader->uses_shadow_to_opacity;
	const RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	const RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	auto pack_ids = [&](RendererRD::ForwardIDType p_type, const RendererRD::ForwardID *p_ids, uint32_t p_count, uint32_t *r_out, uint32_t &r_idx, RSE::LightType p_light_type = RSE::LIGHT_DIRECTIONAL) {
		uint32_t packed[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint32_t idx = 0;
		if (p_count > 0) {
			const bool local = p_type != RendererRD::FORWARD_ID_TYPE_DECAL;
			const uint64_t pass = local ? forward_id_storage_unified->light_pass : p_current_frame;
			const ForwardIDStorageUnified::ForwardIDAllocator &alloc = forward_id_storage_unified->forward_id_allocators[p_type];
			for (uint32_t i = 0; i < p_count && idx < 8; i++) {
				RendererRD::ForwardID fid = p_ids[i];
				if (alloc.last_pass[fid] == pass) {
					uint32_t mapped = alloc.map[fid];
					if (mapped < 0xFFu && !(local && filter_lights && light_storage->is_local_light_zero_emission(p_light_type, mapped))) {
						uint32_t ofs = idx < 4 ? 0 : 1;
						uint32_t shift = (idx & 0x3) << 3;
						packed[ofs] = (packed[ofs] & ~(0xFFu << shift)) | (mapped << shift);
						idx++;
					}
				}
			}
		}
		r_out[0] = packed[0];
		r_out[1] = packed[1];
		r_idx = idx;
	};

	// [B-220-A1]: Particle surfaces never receive projected decals.
	const bool allow_decals = !(p_instance->data && p_instance->data->base_type == RSE::INSTANCE_PARTICLES);
	uint32_t decal_idx = 0;
	if (allow_decals) {
		pack_ids(RendererRD::FORWARD_ID_TYPE_DECAL, p_instance->decals, p_instance->decals_count, p_instance_data->decals, decal_idx);
		if (decal_idx < uint32_t(MAX_RDL_CULL) && texture_storage) {
			uint32_t p_decals[MAX_RDL_CULL] = {};
			const uint32_t p_count = texture_storage->count_intersecting_particle_decals(p_instance->transformed_aabb, p_decals, uint32_t(MAX_RDL_CULL) - decal_idx);
			for (uint32_t pi = 0; pi < p_count && decal_idx < uint32_t(MAX_RDL_CULL); pi++) {
				if (p_decals[pi] < 0xFFu) {
					uint32_t ofs = decal_idx < 4 ? 0 : 1;
					uint32_t shift = (decal_idx & 0x3) << 3;
					p_instance_data->decals[ofs] = (p_instance_data->decals[ofs] & ~(0xFFu << shift)) | (p_decals[pi] << shift);
					decal_idx++;
				}
			}
		}
	} else {
		p_instance_data->decals[0] = 0xFFFFFFFFu;
		p_instance_data->decals[1] = 0xFFFFFFFFu;
	}
	r_info.has_decals = decal_idx > 0 ? 1u : 0u;

	const bool has_particle_lights = light_storage &&
			(light_storage->get_frame_particle_omni_light_count() > 0 || light_storage->get_frame_particle_spot_light_count() > 0);
	if (p_gbuffer_only || (!has_particle_lights && (p_instance->omni_light_count | p_instance->spot_light_count | p_instance->area_light_count | p_instance->reflection_probe_count) == 0u)) {
		p_instance_data->omni_lights[0] = 0xFFFFFFFFu;
		p_instance_data->omni_lights[1] = 0xFFFFFFFFu;
		p_instance_data->spot_lights[0] = 0xFFFFFFFFu;
		p_instance_data->spot_lights[1] = 0xFFFFFFFFu;
		p_instance_data->area_lights[0] = 0xFFFFFFFFu;
		p_instance_data->area_lights[1] = 0xFFFFFFFFu;
		p_instance_data->reflection_probes[0] = 0xFFFFFFFFu;
		p_instance_data->reflection_probes[1] = 0xFFFFFFFFu;
		return;
	}

	uint32_t omni_idx = 0;
	pack_ids(RendererRD::FORWARD_ID_TYPE_OMNI_LIGHT, p_instance->omni_lights, p_instance->omni_light_count, p_instance_data->omni_lights, omni_idx, RSE::LIGHT_OMNI);
	if (omni_idx < uint32_t(MAX_RDL_CULL) && light_storage && light_storage->get_frame_particle_omni_light_count() > 0) {
		uint32_t p_omni[MAX_RDL_CULL] = {};
		const uint32_t p_count = light_storage->count_intersecting_particle_omni_lights(p_instance->transformed_aabb, p_omni, uint32_t(MAX_RDL_CULL) - omni_idx);
		for (uint32_t pi = 0; pi < p_count && omni_idx < uint32_t(MAX_RDL_CULL); pi++) {
			if (p_omni[pi] < 0xFFu) {
				uint32_t ofs = omni_idx < 4 ? 0 : 1;
				uint32_t shift = (omni_idx & 0x3) << 3;
				p_instance_data->omni_lights[ofs] = (p_instance_data->omni_lights[ofs] & ~(0xFFu << shift)) | (p_omni[pi] << shift);
				omni_idx++;
			}
		}
	}
	r_info.omni_lights = SceneShaderAngeUnified::shader_count_for(omni_idx);

	uint32_t spot_idx = 0;
	pack_ids(RendererRD::FORWARD_ID_TYPE_SPOT_LIGHT, p_instance->spot_lights, p_instance->spot_light_count, p_instance_data->spot_lights, spot_idx, RSE::LIGHT_SPOT);
	if (spot_idx < uint32_t(MAX_RDL_CULL) && light_storage && light_storage->get_frame_particle_spot_light_count() > 0) {
		uint32_t p_spot[MAX_RDL_CULL] = {};
		const uint32_t p_count = light_storage->count_intersecting_particle_spot_lights(p_instance->transformed_aabb, p_spot, uint32_t(MAX_RDL_CULL) - spot_idx);
		for (uint32_t pi = 0; pi < p_count && spot_idx < uint32_t(MAX_RDL_CULL); pi++) {
			if (p_spot[pi] < 0xFFu) {
				uint32_t ofs = spot_idx < 4 ? 0 : 1;
				uint32_t shift = (spot_idx & 0x3) << 3;
				p_instance_data->spot_lights[ofs] = (p_instance_data->spot_lights[ofs] & ~(0xFFu << shift)) | (p_spot[pi] << shift);
				spot_idx++;
			}
		}
	}
	r_info.spot_lights = SceneShaderAngeUnified::shader_count_for(spot_idx);

	uint32_t area_idx = 0;
	pack_ids(RendererRD::FORWARD_ID_TYPE_AREA_LIGHT, p_instance->area_lights, p_instance->area_light_count, p_instance_data->area_lights, area_idx, RSE::LIGHT_AREA);
	r_info.area_lights = SceneShaderAngeUnified::shader_count_for(area_idx);

	uint32_t rprobes[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
	if (p_instance->reflection_probe_count > 0) {
		const ForwardIDStorageUnified::ForwardIDAllocator &rp_alloc = forward_id_storage_unified->forward_id_allocators[RendererRD::FORWARD_ID_TYPE_REFLECTION_PROBE];
		ForwardIDByMapSort sorted_probes[MAX_RDL_CULL];
		for (uint32_t i = 0; i < p_instance->reflection_probe_count; i++) {
			sorted_probes[i].forward_id = p_instance->reflection_probes[i];
			sorted_probes[i].map = rp_alloc.map[p_instance->reflection_probes[i]];
		}
		SortArray<ForwardIDByMapSort> sort_array;
		sort_array.sort(sorted_probes, p_instance->reflection_probe_count);
		uint32_t ridx = 0;
		for (uint32_t i = 0; i < p_instance->reflection_probe_count && ridx < 8; i++) {
			if (rp_alloc.last_pass[sorted_probes[i].forward_id] == p_current_frame && sorted_probes[i].map < 0xFFu) {
				uint32_t ofs = ridx < 4 ? 0 : 1;
				uint32_t shift = (ridx & 0x3) << 3;
				rprobes[ofs] = (rprobes[ofs] & ~(0xFFu << shift)) | (sorted_probes[i].map << shift);
				ridx++;
			}
		}
	}
	p_instance_data->reflection_probes[0] = rprobes[0];
	p_instance_data->reflection_probes[1] = rprobes[1];
	r_info.has_local_lights = (r_info.omni_lights | r_info.spot_lights | r_info.area_lights) != 0;
}

bool RenderAngeUnified::_update_voxel_surfaces(const PagedArray<RenderGeometryInstance *> &p_region) {
	// Match exactly the opaque surfaces submitted by PASS_MODE_VOXEL. Visibility
	// ranges can change membership within a single snapped probe region.
	bool same = voxel_surfaces_valid;
	voxel_surfaces_valid = false;
	if (world_voxels.uses_reflections() || get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED) {
		return false;
	}
	uint32_t count = 0;
	for (uint32_t i = 0; i < p_region.size(); ++i) {
		const auto *inst = static_cast<const GeometryInstanceAngeUnified *>(p_region[i]);
		for (const auto *surf = inst->surface_caches; surf; surf = surf->next) {
			if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
				continue;
			}
			if (inst->data->base_type != RSE::INSTANCE_MESH || inst->mesh_instance.is_valid() || inst->data->skeleton.is_valid() ||
					!surf->material || surf->shader->uses_dynamic_voxel_inputs || surf->shader->unshaded) {
				return false;
			}
			const VoxelSurface current{ inst->voxel_revision, surf->material->param_version, surf->shader->pipeline_hash_map.get_clear_generation() };
			if (count == voxel_surfaces.size()) {
				same = false;
				voxel_surfaces.push_back(current);
			} else {
				VoxelSurface &old = voxel_surfaces[count];
				same = same && old.instance_revision == current.instance_revision &&
						old.material_version == current.material_version && old.shader_generation == current.shader_generation;
				old = current;
			}
			++count;
		}
	}
	same = same && count == voxel_surfaces.size();
	voxel_surfaces.resize(count);
	voxel_surfaces_valid = true;
	return same;
}

RenderAngeUnified::TileLightFeatures RenderAngeUnified::_build_unified_lighting_and_shadows(RenderDataRD *p_render_data, Ref<RenderBufferDataAngeUnified> p_rb_data, bool p_is_reflection_probe, const Color &p_default_bg_color, const Color &p_flat_reflection, bool p_water, bool p_has_water, bool p_time_water) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	const uint64_t frame = RSG::rasterizer->get_frame_number();

	const auto quality = RendererEnvironmentStorage::get_singleton()->environment_get_unified_lighting(p_render_data->environment);
	active_ubo_cpu = AngeUnifiedParamsUBO{};
	light_storage->fill_directional_soft_cone_radii(p_render_data->directional_light_count, active_ubo_cpu.dir_soft_cone_radius, 8);
	WaterNearSource near_source;
	if (!p_is_reflection_probe && p_render_data->render_buffers.is_valid()) {
		const auto view = get_viewport_water_medium(p_render_data->render_buffers->get_render_target(), &near_source);
		active_ubo_cpu.water_view = view.optics;
		active_ubo_cpu.water_profile = view.profile;
		// The profile projection publishes final viewport bounds in control.yz.
		// Supply the same values for views that do not dispatch that compute pass.
		auto &profile = active_ubo_cpu.water_profile;
		if (view.optics.extinction[3] != 0.0f && (profile.control[0] <= 0.5f || p_rb_data.is_null())) {
			profile.set_distance_bounds(view.optics.waterline);
		}
	}
	const WaterBudgetGovernor budget = !p_is_reflection_probe && p_rb_data.is_valid() ? p_rb_data->draw_budget : WaterBudgetGovernor();
	const int tier = quality.resolved_water_tier();
	const bool rt_active = !p_is_reflection_probe && p_has_water && budget.pyramid.active && water_rt.get_tlas().is_valid();
	active_ubo_cpu.water_budget[0] = rt_active ? 8 : budget.ssr_steps();
	active_ubo_cpu.water_budget[1] = tier == 0 ? -1.0f : float(budget.budget_level);
	active_ubo_cpu.water_budget[2] = budget.budget_level < 2;
	active_ubo_cpu.water_budget[3] = budget.budget_level >= 3 ? 2.0f : 1.0f;
	active_ubo_cpu.water_tier_flags[0] = float(tier);
	// Numeric bit mask: bit 0 enables refraction dispersion, bit 1 enables glints, bit 4 selects a built TLAS for this view.
	active_ubo_cpu.water_tier_flags[1] = float((tier >= 2 && budget.pyramid.active && budget.budget_level < 2 ? 1 : 0) | (budget.budget_level < 3 ? 2 : 0) | (rt_active ? 16 : 0));
	active_ubo_cpu.water_tier_flags[2] = quality.water_reflection_scale;
	current_water_caustics = RID();
	current_water_wave = RID();
	current_water_height = RID();
	current_water_shafts = RID();
	sky.sky_scene_state.water_shafts = RID();
	sky.sky_scene_state.water_caustics = RID();
	const auto &medium = active_ubo_cpu.water_view;
	if (!medium.extinction[3]) {
		active_ubo_cpu.water_reflection_params[3] = medium.scatter[3];
	}
	active_ubo_cpu.flat_reflection[0] = p_flat_reflection.r;
	active_ubo_cpu.flat_reflection[1] = p_flat_reflection.g;
	active_ubo_cpu.flat_reflection[2] = p_flat_reflection.b;
	active_ubo_cpu.sdsm_active = !p_is_reflection_probe && p_rb_data.is_valid() && p_rb_data->sdsm.requested && p_rb_data->sdsm.depths.x > 0.0;
	current_screen_gi = {};
	current_prev_depth_tex = RID();
	shadow_tiles.active = false;

	if (p_is_reflection_probe || p_rb_data.is_null()) {
		if (p_is_reflection_probe && p_render_data->render_shadow_count > 0) {
			_render_scene_shadows(p_render_data, RID(), Vector3());
		}
		// Cubemap faces may read a completed M2 volume from the same scenario.
		// Screen histories and other reflection probes are never sources here.
		if (p_is_reflection_probe && quality.world_bounce && world_voxels.is_valid() && world_voxels.matches_reflection(light_storage->reflection_probe_instance_get_atlas(p_render_data->reflection_probe), p_render_data->environment)) {
			RID probe = light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe);
			const uint32_t mask = light_storage->reflection_probe_get_cull_mask(probe);
			if (world_voxels.matches_layers(mask) && world_probe_gain > 0.0f) {
				const Vector3 origin = world_voxels.get_bounds().position;
				for (int k = 0; k < 3; k++) {
					active_ubo_cpu.gi_cascade_origin_inv_step[0][k] = origin[k];
				}
				active_ubo_cpu.gi_cascade_origin_inv_step[0][3] = 1.0f;
				active_ubo_cpu.gi_cascade_scroll_offset[0][0] = 1.0f;
				active_ubo_cpu.gi_params0[0] = world_probe_gain;
			}
		}
		RD::get_singleton()->buffer_update(unified_params_ubo, 0, sizeof(AngeUnifiedParamsUBO), &active_ubo_cpu);
		return {};
	}

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	p_rb_data->ensure_allocated(rb->get_base_data_format());
	current_prev_depth_tex = (p_rb_data->prev_frame_valid && rb->get_view_count() == 1) ? p_rb_data->last_resolved_depth : RID();

	const Transform3D &cam_xform = p_render_data->scene_data->cam_transform;
	const Transform3D view_inv_xform = cam_xform.affine_inverse();
	const Projection &cam_proj = p_render_data->scene_data->cam_projection;

	// 1. Gather primary DirectionalLight (for RSM GI) + up to 128 Z-Binned Local Lights:
	RID primary_sun_instance;
	Vector3 sun_dir_to_light(0.35f, 0.85f, 0.38f);
	sun_dir_to_light.normalize();
	Color sun_illuminance(0, 0, 0, 1);

	uint32_t all_gbuf_receivers_or = 0;
	for (uint32_t i = 0; i < receiver_mask_count; i++) {
		all_gbuf_receivers_or |= tile_lighting_constants.receiver_masks[i];
	}
	// Inspect the same faded radiance, atlas availability and layer masks as the GPU.
	const auto local_light = [light_storage](uint32_t p_type, uint32_t p_index) -> const auto & {
		if (p_type == 0u) {
			return light_storage->get_omni_light_data()[p_index];
		}
		if (p_type == 1u) {
			return light_storage->get_spot_light_data()[p_index];
		}
		return light_storage->get_area_light_data()[p_index];
	};
	TileLightFeatures lights;
	zbin_view = view_inv_xform;
	scratch_zbin_entries.clear();
	Plane sides[4];
	bool have_sides = false;
	for (uint32_t i = 0; i < p_render_data->lights->size(); i++) {
		RID li = (*p_render_data->lights)[i];
		RID base = light_storage->light_instance_get_base_light(li);
		RSE::LightType ltype = light_storage->light_get_type(base);

		if (ltype == RSE::LIGHT_DIRECTIONAL) {
			if (light_storage->light_directional_get_sky_mode(base) != RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY) {
				if (light_storage->light_get_param(base, RSE::LIGHT_PARAM_SIZE) > 0.0f) {
					lights.directional_size = true;
					lights.has_light_size = true;
				}
				if (primary_sun_instance.is_null()) {
					primary_sun_instance = li;
					Transform3D lxform = light_storage->light_instance_get_base_transform(li);
					sun_dir_to_light = lxform.basis.xform(Vector3(0, 0, 1)).normalized();
					Color lcol = light_storage->light_get_color(base).srgb_to_linear();
					float lenergy = light_storage->light_get_param(base, RSE::LIGHT_PARAM_ENERGY);
					if (is_using_physical_light_units()) {
						lenergy *= light_storage->light_get_param(base, RSE::LIGHT_PARAM_INTENSITY);
					} else {
						lenergy *= Math::PI;
					}
					if (p_render_data->camera_attributes.is_valid()) {
						lenergy *= RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
					}
					sun_illuminance = Color(lcol.r * lenergy, lcol.g * lenergy, lcol.b * lenergy, 1.0f);
				}
			}
			continue;
		}

		RendererRD::ForwardIDType fid_type = RendererRD::FORWARD_ID_MAX;
		uint32_t type_code = 0;
		float extra_rad = 0.0f;
		if (ltype == RSE::LIGHT_OMNI) {
			fid_type = RendererRD::FORWARD_ID_TYPE_OMNI_LIGHT;
			type_code = 0u;
		} else if (ltype == RSE::LIGHT_SPOT) {
			fid_type = RendererRD::FORWARD_ID_TYPE_SPOT_LIGHT;
			type_code = 1u;
		} else if (ltype == RSE::LIGHT_AREA) {
			fid_type = RendererRD::FORWARD_ID_TYPE_AREA_LIGHT;
			type_code = 2u;
			extra_rad = light_storage->light_area_get_size(base).length() * 0.5f;
		} else {
			continue;
		}

		RendererRD::ForwardID fid = light_storage->light_instance_get_forward_id(li);
		const auto &alloc = forward_id_storage_unified->forward_id_allocators[fid_type];
		if ((uint32_t)fid >= alloc.last_pass.size() || alloc.last_pass[fid] != forward_id_storage_unified->light_pass) {
			continue;
		}
		// Forward draws also use paired lights outside the grid. Atlas availability
		// and distance fade can only reduce the uploaded shadow opacity.
		if (!lights.punctual_shadows && quality.local_shadows && ltype != RSE::LIGHT_AREA &&
				light_storage->light_has_shadow(base) && light_storage->light_get_param(base, RSE::LIGHT_PARAM_SHADOW_OPACITY) > 0.001f) {
			lights.punctual_shadows = true;
		}
		uint32_t buf_idx = alloc.map[fid];
		if (light_storage->is_local_light_zero_emission(ltype, buf_idx)) {
			continue;
		}
		Transform3D lxform = light_storage->light_instance_get_base_transform(li);
		Vector3 vpos = view_inv_xform.xform(lxform.origin);
		float rad = MAX(0.05f, light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE) + extra_rad);
		const float vz = -vpos.z;
		const float z_near = p_render_data->scene_data->z_near;
		const float z_far = p_render_data->scene_data->z_far;
		const float min_depth = MIN(0.01f, z_near);

		ZBinLightGrid::LightEntry entry;
		entry.packed_type_and_index = (type_code << 30u) | (buf_idx & 0x3FFFFFFFu);
		entry.cull_mask = light_storage->light_instance_get_cull_mask(li);
		entry.view_pos = vpos;
		entry.radius = rad;
		entry.min_view_z = MAX(min_depth, vz - rad);
		entry.max_view_z = vz + rad;
		if (ltype == RSE::LIGHT_SPOT) {
			const Vector3 dir = view_inv_xform.basis.xform(lxform.basis.xform(Vector3(0, 0, -1))).normalized();
			const float angle = light_storage->light_get_param(base, RSE::LIGHT_PARAM_SPOT_ANGLE);
			const float spot_deg = CLAMP(angle, 0.0f, 89.5f);
			const float theta = Math::deg_to_rad(spot_deg);
			const float cos_t = Math::cos(theta);
			const float sin_t = Math::sin(theta);
			entry.cone_apex = vpos;
			entry.cone_dir = dir;
			entry.cone_range = rad;
			// At large view coordinates, rounding the shifted sphere center alone
			// can exceed a millimeter. Keep at least a few ULPs of headroom.
			const float margin = MAX(1e-3f, 4.0f * std::numeric_limits<float>::epsilon() * (float(vpos.length()) + rad));

			// LightStorage passes angles up to 180 degrees through to the shader.
			// Keep the range sphere for sectors wider than the supported cone.
			if (angle == spot_deg && !dir.is_zero_approx()) {
				entry.cone_cos = cos_t;
				entry.cone_tan = sin_t / MAX(cos_t, 1e-4f);
				const bool wide = cos_t < 0.70710678f;
				const float d = wide ? rad * cos_t : rad / (2.0f * cos_t);
				const Vector3 sphere_center = vpos + dir * d;
				const float sphere_r = wide ? rad * sin_t : d;

				// Support of the finite spherical sector along both view-depth axes.
				const float cos_a = CLAMP(float(-dir.z), -1.0f, 1.0f);
				const float alpha = Math::acos(cos_a);
				const float beta = float(Math::PI) - alpha;
				const float cone_max_vz = vz + (alpha <= theta ? rad : MAX(0.0f, rad * Math::cos(alpha - theta)));
				const float cone_min_vz = vz - (beta <= theta ? rad : MAX(0.0f, rad * Math::cos(beta - theta)));
				const float sphere_vz = -sphere_center.z;
				entry.min_view_z = MAX(min_depth, MAX(cone_min_vz, sphere_vz - sphere_r) - margin);
				entry.max_view_z = MIN(cone_max_vz, sphere_vz + sphere_r) + margin;
				entry.view_pos = sphere_center;
				entry.radius = sphere_r + margin;
			} else {
				entry.radius += margin;
				entry.min_view_z = MAX(min_depth, vz - entry.radius);
				entry.max_view_z = vz + entry.radius;
			}
		}
		if (entry.max_view_z < z_near || entry.min_view_z > z_far) {
			continue;
		}
		const auto &data = local_light(type_code, buf_idx);
		entry.contributes = (p_has_water || (data.mask & all_gbuf_receivers_or) != 0u) && (data.color[0] != 0.0f || data.color[1] != 0.0f || data.color[2] != 0.0f);
		entry.volumetric = ltype != RSE::LIGHT_AREA && light_storage->light_get_param(base, RSE::LIGHT_PARAM_VOLUMETRIC_FOG_ENERGY) > 0.0f;
		entry.contributes |= entry.volumetric && NearVolumetricFog::mode(rb.ptr()) == 2;
		entry.contributes |= entry.volumetric && p_render_data->fog_volumes && p_render_data->fog_volumes->size() != 0;
		scratch_zbin_entries.push_back(entry);
		lights.types |= 1u << type_code;
		// Scene culling tests AABBs and allows ignore_all_culling. Refine the tile
		// specialization with the jittered frustum, retaining grid order and the
		// original 128-light selection for custom water shaders.
		if (ltype == RSE::LIGHT_AREA || p_render_data->scene_data->view_count > 1) {
			lights.visible_types |= 1u << type_code;
		} else if (!(lights.visible_types & (1u << type_code))) {
			if (!have_sides) {
				const Projection projection = p_render_data->scene_data->get_cam_projection();
				for (int j = 0; j < 4; j++) {
					sides[j] = projection.get_projection_plane(Projection::Planes(Projection::PLANE_LEFT + j));
				}
				have_sides = true;
			}
			const real_t padded_radius = rad + CMP_EPSILON * MAX(real_t(1), vpos.length());
			if (sides[0].distance_to(vpos) <= padded_radius && sides[1].distance_to(vpos) <= padded_radius &&
					sides[2].distance_to(vpos) <= padded_radius && sides[3].distance_to(vpos) <= padded_radius) {
				lights.visible_types |= 1u << type_code;
			}
		}
		if (light_storage->light_get_param(base, RSE::LIGHT_PARAM_SIZE) > 0.0f) {
			lights.has_light_size = true;
		}
		if (ltype == RSE::LIGHT_AREA && light_storage->light_area_get_texture(base).is_valid()) {
			lights.area_texture = true;
		}
		if (ltype != RSE::LIGHT_AREA && light_storage->light_get_projector(base).is_valid()) {
			lights.projector = true;
		} else if (ltype == RSE::LIGHT_AREA && light_storage->light_has_shadow(base)) {
			lights.area_shadows = true;
			lights.has_light_size = true;
		}
	}

	// Inject GPU particle omni & spot lights into ZBinLightGrid so deferred tile lighting shades them.
	// Spatial clusters for `is_gpu_topk` lights share `(buffer_index, count)`, so deduplicate per unique
	// `(type_code, buf_idx)` and merge their union bounding sphere before pushing into `scratch_zbin_entries`.
	uint32_t particle_omni_min_idx = UINT32_MAX;
	uint32_t particle_spot_min_idx = UINT32_MAX;
	{
		const float z_near = p_render_data->scene_data->z_near;
		const float z_far = p_render_data->scene_data->z_far;
		const float min_depth = MIN(0.01f, z_near);
		struct MergedParticleLight {
			uint32_t buf_idx = 0u;
			Vector3 world_pos;
			float radius = 0.0f;
			bool volumetric = false;
		};
		auto inject_particle_lights = [&](const LocalVector<RendererRD::LightStorage::ParticleOmniLightEntry> &p_entries, uint32_t p_type_code, uint32_t &r_min_idx) {
			if (p_entries.is_empty()) {
				return;
			}
			LocalVector<MergedParticleLight> merged;
			HashMap<uint32_t, uint32_t> slot_by_buf_idx;
			for (uint32_t i = 0; i < p_entries.size(); ++i) {
				const auto &pe = p_entries[i];
				if (pe.count == 0u || pe.radius <= 0.0f) {
					continue;
				}
				r_min_idx = MIN(r_min_idx, pe.buffer_index);
				const float rad = MAX(0.05f, pe.radius);
				for (uint32_t k = 0; k < pe.count; ++k) {
					const uint32_t buf_idx = pe.buffer_index + k;
					uint32_t *existing_slot = slot_by_buf_idx.getptr(buf_idx);
					if (existing_slot) {
						MergedParticleLight &m = merged[*existing_slot];
						m.volumetric |= pe.volumetric;
						const Vector3 delta = pe.world_position - m.world_pos;
						const float dist = delta.length();
						if (dist + rad <= m.radius) {
							// New sphere is contained in existing sphere.
						} else if (dist + m.radius <= rad) {
							m.world_pos = pe.world_position;
							m.radius = rad;
						} else if (dist > CMP_EPSILON) {
							const float new_radius = 0.5f * (dist + m.radius + rad);
							m.world_pos = m.world_pos + delta * ((new_radius - m.radius) / dist);
							m.radius = new_radius;
						} else {
							m.radius = MAX(m.radius, rad);
						}
					} else {
						slot_by_buf_idx.insert(buf_idx, merged.size());
						merged.push_back({ buf_idx, pe.world_position, rad, pe.volumetric });
					}
				}
			}
			for (uint32_t i = 0; i < merged.size(); ++i) {
				const MergedParticleLight &m = merged[i];
				const Vector3 vpos = view_inv_xform.xform(m.world_pos);
				const float rad = MAX(0.05f, m.radius);
				const float vz = -vpos.z;
				const float min_vz = MAX(min_depth, vz - rad);
				const float max_vz = vz + rad;
				if (max_vz < z_near || min_vz > z_far) {
					continue;
				}
				ZBinLightGrid::LightEntry ze;
				ze.packed_type_and_index = (p_type_code << 30u) | (m.buf_idx & 0x3FFFFFFFu);
				ze.cull_mask = 0xFFFFFFFFu;
				ze.view_pos = vpos;
				ze.radius = rad;
				ze.min_view_z = min_vz;
				ze.max_view_z = max_vz;
				ze.volumetric = m.volumetric;
				ze.contributes = (p_has_water || all_gbuf_receivers_or != 0u) ||
						(ze.volumetric && (NearVolumetricFog::mode(rb.ptr()) == 2 || (p_render_data->fog_volumes && p_render_data->fog_volumes->size() != 0)));
				scratch_zbin_entries.push_back(ze);
				lights.types |= 1u << p_type_code;
				lights.visible_types |= 1u << p_type_code;
			}
		};
		inject_particle_lights(light_storage->get_frame_particle_omni_lights(), 0u, particle_omni_min_idx);
		inject_particle_lights(light_storage->get_frame_particle_spot_lights(), 1u, particle_spot_min_idx);
	}

	// When total lights exceed the 128-light Z-bin cap, prioritize contributing
	// nearest-to-camera lights first so tail spot/particle lights are not starved.
	if (scratch_zbin_entries.size() > ANGE_ZBIN_MAX_LIGHTS) {
		std::sort(
				scratch_zbin_entries.ptr(),
				scratch_zbin_entries.ptr() + scratch_zbin_entries.size(),
				[](const ZBinLightGrid::LightEntry &a, const ZBinLightGrid::LightEntry &b) {
					if (a.contributes != b.contributes) {
						return a.contributes;
					}
					if (a.min_view_z != b.min_view_z) {
						return a.min_view_z < b.min_view_z;
					}
					return a.packed_type_and_index < b.packed_type_and_index;
				});
	}

	// Match RenderSceneDataRD's framebuffer Y flip and clip-space TAA jitter.
	const uint32_t grid_views = p_render_data->scene_data->view_count;
	Projection grid_projections[RendererSceneRender::MAX_RENDER_VIEWS];
	if (grid_views == 1) {
		Projection correction;
		correction.set_depth_correction(p_render_data->scene_data->flip_y);
		correction.add_jitter_offset(p_render_data->scene_data->taa_jitter);
		grid_projections[0] = correction * cam_proj;
	} else {
		for (uint32_t v = 0; v < grid_views; v++) {
			grid_projections[v] = p_render_data->scene_data->get_view_projection(v);
		}
	}
	const PagedArray<RID> no_fog_volumes;
	zbin_light_grid.build(
			rb->get_effective_internal_size(),
			grid_projections,
			grid_views, view_inv_xform,
			p_render_data->scene_data->z_near,
			p_render_data->scene_data->z_far,
			scratch_zbin_entries.ptr(),
			scratch_zbin_entries.size(),
			p_render_data->fog_volumes ? *p_render_data->fog_volumes : no_fog_volumes,
			active_ubo_cpu);

	lights.check_receiver_mask = receiver_mask_count != 1 || p_has_water || NearVolumetricFog::mode(rb.ptr()) == 2 || zbin_light_grid.get_fog_count() > 0;
	for (uint32_t i = 0; i < p_render_data->directional_light_count; i++) {
		const auto &data = light_storage->get_directional_light_data()[i];
		if (data.energy == 0.0f) {
			continue;
		}
		// Separate RGB clamps would lose cancellation between signed light contributions.
		lights.has_negative_light |= data.energy < 0.0f || data.color[0] < 0.0f || data.color[1] < 0.0f || data.color[2] < 0.0f;
		// Directionals also feed fog and cannot be compacted like grid entries.
		if ((data.mask & all_gbuf_receivers_or) == 0u) {
			lights.check_receiver_mask = true;
			continue;
		}
		lights.has_light_size |= data.size > 0.0f;
		lights.has_directional_shadows |= data.shadow_opacity > 0.001f;
	}
	// Water also uses the grid. Specialize tile lighting only for packed lights
	// that overlap a G-buffer receiver, keeping the wider set for water draws.
	for (uint32_t slot = 0; slot < active_ubo_cpu.capsule_and_zbin_counts[3]; slot++) {
		const uint32_t packed = zbin_light_grid.get_packed_light(slot);
		const uint32_t type = packed >> 30u;
		const uint32_t idx = packed & 0x3fffffffu;
		if ((type == 0u && idx >= particle_omni_min_idx) || (type == 1u && idx >= particle_spot_min_idx)) {
			// GPU-written particle lights have no CPU LightData entry; enable their tile lighting loop.
			if (all_gbuf_receivers_or != 0u) {
				lights.tile_types |= 1u << type;
			}
			continue;
		}
		const auto &data = local_light(type, idx);
		lights.has_negative_light |= data.color[0] < 0.0f || data.color[1] < 0.0f || data.color[2] < 0.0f;
		const bool shadow = data.shadow_opacity > 0.001f;
		const bool textured = data.projector_rect[0] != 0.0f || data.projector_rect[1] != 0.0f ||
				data.projector_rect[2] != 0.0f || data.projector_rect[3] != 0.0f;
		if ((data.mask & all_gbuf_receivers_or) != 0u) {
			lights.tile_types |= 1u << type;
		}
		if (type == 2u) {
			lights.area_texture |= textured;
			lights.area_shadows |= shadow;
		} else {
			lights.projector |= textured;
			lights.has_local_light_size |= data.size > 0.0f;
			lights.has_omni_shadows |= type == 0u && shadow;
			lights.has_spot_shadows |= type == 1u && shadow;
		}
	}

	if (rb->get_atmosphere_terrain().is_valid() && RD::get_singleton()->texture_is_valid(rb->get_atmosphere_terrain())) {
		const auto rect = rb->get_atmosphere_terrain_rect();
		for (int i = 0; i < 4; ++i) {
			active_ubo_cpu.fog_terrain_rect[i] = rect[i];
		}
		const auto heights = rb->get_atmosphere_height_range();
		active_ubo_cpu.fog_terrain_heights[0] = heights.x;
		active_ubo_cpu.fog_terrain_heights[1] = heights.y;
	}

	active_ubo_cpu.fog_terrain_heights[2] = RendererEnvironmentStorage::get_singleton()->environment_get_volumetric_light(p_render_data->environment).quality;
	active_ubo_cpu.fog_terrain_heights[3] = time;

	// 2. Collect Skinned Character Capsules (<= 16) for Grounded Shoe/Foot Ambient AO:
	uint32_t capsule_count = 0;
	if (quality.capsule_shadows) {
		for (uint32_t i = 0; i < scratch_skinned_instances.size() && capsule_count < ANGE_MAX_CAPSULE_SHADOWS; i++) {
			GeometryInstanceAngeUnified *inst = scratch_skinned_instances[i];
			const AABB &wb = inst->transformed_aabb;
			if (wb.size.length_squared() < 0.01f || wb.size.length_squared() > 400.0f) {
				continue;
			}
			float d2 = wb.get_center().distance_squared_to(cam_xform.origin);
			if (d2 < 2500.0f) {
				float rad = CLAMP(MIN(wb.size.x, wb.size.z) * 0.32f, 0.12f, 0.85f);
				Vector3 bottom(wb.position.x + wb.size.x * 0.5f, wb.position.y + rad, wb.position.z + wb.size.z * 0.5f);
				Vector3 top(bottom.x, MAX(bottom.y + 0.1f, wb.position.y + wb.size.y - rad), bottom.z);
				active_ubo_cpu.capsule_p0_radius[capsule_count][0] = bottom.x;
				active_ubo_cpu.capsule_p0_radius[capsule_count][1] = bottom.y;
				active_ubo_cpu.capsule_p0_radius[capsule_count][2] = bottom.z;
				active_ubo_cpu.capsule_p0_radius[capsule_count][3] = rad;
				active_ubo_cpu.capsule_p1_strength[capsule_count][0] = top.x;
				active_ubo_cpu.capsule_p1_strength[capsule_count][1] = top.y;
				active_ubo_cpu.capsule_p1_strength[capsule_count][2] = top.z;
				active_ubo_cpu.capsule_p1_strength[capsule_count][3] = 0.65f;
				capsule_count++;
			}
		}
	}
	active_ubo_cpu.capsule_and_zbin_counts[0] = capsule_count;

	RENDER_TIMESTAMP("Unified: Shadow Maps");
	const bool tile_pcss = lights.has_directional_shadows && p_render_data->directional_light_soft_shadows && rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED;
	_render_scene_shadows(p_render_data, quality.world_bounce ? primary_sun_instance : RID(), sun_dir_to_light, tile_pcss);
	RENDER_TIMESTAMP("Unified: GI Setup");

	RENDER_TIMESTAMP("Unified WorldVoxels");
	if (p_render_data->render_sdfgi_region_count > 0) {
		RENDER_TIMESTAMP("Unified: GI Voxel Capture");
		uint32_t sun_mask = 0;
		Color indirect_sun = sun_illuminance;
		if (primary_sun_instance.is_valid()) {
			RID base = light_storage->light_instance_get_base_light(primary_sun_instance);
			sun_mask = light_storage->light_get_cull_mask(base);
			indirect_sun *= light_storage->light_get_param(base, RSE::LIGHT_PARAM_INDIRECT_ENERGY) * (light_storage->light_is_negative(base) ? -1.0f : 1.0f);
		}
		const auto &region = p_render_data->render_sdfgi_regions[0].instances;
		// Track time/vertex/skin-animated instances into a bounded dirty box rather than
		// disqualifying the entire volume; only unbounded or non-mesh instances force full reuse loss.
		_update_dirty_geometry_instances();
		auto *meshes = RendererRD::MeshStorage::get_singleton();
		bool reusable = true;
		bool has_dynamic_aabb = false;
		AABB dynamic_aabb;
		for (uint32_t i = 0; reusable && i < region.size(); i++) {
			const auto *inst = static_cast<const GeometryInstanceAngeUnified *>(region[i]);
			for (const auto *surf = inst->surface_caches; surf; surf = surf->next) {
				if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
					continue;
				}
				const auto *shader = surf->shader;
				if (inst->data->base_type != RSE::INSTANCE_MESH || !inst->transformed_aabb.is_finite() ||
						shader->uses_camera_dependent_vertex() || shader->uses_point_size ||
						!inst->store_transform_cache || !inst->data->aabb.encloses(meshes->mesh_surface_get_aabb(surf->surface))) {
					reusable = false;
					break;
				}
				if (inst->mesh_instance.is_valid() || inst->data->skeleton.is_valid() ||
						shader->uses_time || shader->uses_vertex || meshes->mesh_surface_is_dynamic(surf->surface)) {
					dynamic_aabb = has_dynamic_aabb ? dynamic_aabb.merge(inst->transformed_aabb) : inst->transformed_aabb;
					has_dynamic_aabb = true;
				}
			}
		}
		world_voxels.begin_capture(p_render_data, sun_dir_to_light, indirect_sun, sun_mask, is_using_physical_light_units(), reusable, _update_voxel_surfaces(region), has_dynamic_aabb, dynamic_aabb);
		if (world_voxels.needs_geometry_capture()) {
			PagedArray<RenderGeometryInstance *> filtered;
			if (world_voxels.is_incremental_capture()) {
				filtered.set_page_pool(&scratch_page_pool);
				const AABB dirty = world_voxels.get_dirty_aabb().grow(RendererUtilities::VOXEL_CAPTURE_MARGIN);
				for (uint32_t i = 0; i < region.size(); i++) {
					if (dirty.intersects_inclusive(static_cast<GeometryInstanceAngeUnified *>(region[i])->transformed_aabb)) {
						filtered.push_back(region[i]);
					}
				}
			}
			const auto &capture_instances = world_voxels.is_incremental_capture() ? filtered : region;
			const Vector3 center = world_voxels.get_bounds(true).get_center();
			Projection projection;
			projection.set_orthogonal(-16, 16, -16, 16, 0.05, 33.0);
			_render_shadow_begin();
			for (int axis = 0; axis < 3; axis++) {
				Vector3 z;
				z[axis] = 1.0;
				Vector3 up = axis == 1 ? Vector3(0, 0, 1) : Vector3(0, 1, 0);
				Transform3D capture(Basis::looking_at(-z, up), center + 16.5 * z);
				_render_shadow_append(world_voxels.get_framebuffer(), capture_instances, projection, capture, 33.0f, 0, 0, false, false, false,
						1.0f, 0.0f, Rect2i(), true, true, true, true, nullptr, cam_xform, false, axis, PASS_MODE_VOXEL);
			}
			_render_shadow_process();
			_render_shadow_end(Ref<RenderSceneBuffersRD>());
		}
	}
	RENDER_TIMESTAMP("World Voxel Integrate");
	world_voxels.integrate(frame);

	// 4. Update Zero-Bake Real-Time Hybrid GI (3-Cascade World Probes + Quarter-Res Screen Probes & Contact AO):
	Color flat_ambient = p_default_bg_color.srgb_to_linear();
	const bool enable_gi = quality.world_bounce;
	const bool world_reflections = world_voxels.wants_reflections(quality.world_reflections) &&
			(!is_environment(p_render_data->environment) || environment_get_reflection_source(p_render_data->environment) != RSE::ENV_REFLECTION_SOURCE_DISABLED);
	float ssao_radius = 1.35f;
	float ssao_intensity = 1.35f;

	if (is_environment(p_render_data->environment)) {
		RSE::EnvironmentBG bg = environment_get_background(p_render_data->environment);
		RSE::EnvironmentAmbientSource amb_src = environment_get_ambient_source(p_render_data->environment);
		// Match scene-data ambient source selection for the outer cascades.
		// The sky octmap has its own visibility integral in the lighting pass.
		flat_ambient = Color(0, 0, 0);
		if (amb_src == RSE::ENV_AMBIENT_SOURCE_BG && (bg == RSE::ENV_BG_COLOR || bg == RSE::ENV_BG_CLEAR_COLOR)) {
			const Color background = bg == RSE::ENV_BG_COLOR ? environment_get_bg_color(p_render_data->environment) : p_default_bg_color;
			flat_ambient = background.srgb_to_linear() * environment_get_bg_energy_multiplier(p_render_data->environment);
		} else if (amb_src == RSE::ENV_AMBIENT_SOURCE_COLOR) {
			flat_ambient = environment_get_ambient_light(p_render_data->environment).srgb_to_linear() * environment_get_ambient_light_energy(p_render_data->environment);
		}

		if (RendererEnvironmentStorage::get_singleton()->environment_get_ssao_enabled(p_render_data->environment)) {
			ssao_radius = CLAMP(RendererEnvironmentStorage::get_singleton()->environment_get_ssao_radius(p_render_data->environment), 0.25f, 4.0f);
			ssao_intensity = CLAMP(RendererEnvironmentStorage::get_singleton()->environment_get_ssao_intensity(p_render_data->environment), 0.2f, 3.0f);
		}
	}

	RENDER_TIMESTAMP("Unified HybridGI");
	hybrid_gi.update_world_and_screen_probes(
			rb, p_render_data->environment,
			cam_xform,
			world_voxels.is_valid() ? world_voxels.get_bounds() : AABB(),
			p_rb_data->screen_history,
			sun_dir_to_light,
			sun_illuminance,
			flat_ambient,
			flat_ambient,
			quality,
			world_reflections,
			enable_gi,
			ssao_radius,
			ssao_intensity,
			p_rb_data->last_resolved_color,
			current_prev_depth_tex,
			p_rb_data->prev_frame_valid, p_water,
			active_ubo_cpu,
			current_screen_gi);
	active_ubo_cpu.gi_cascade_scroll_offset[0][0] = world_voxels.is_valid() && (quality.voxel_visibility || world_reflections) ? 1.0f : 0.0f;
	active_ubo_cpu.gi_cascade_scroll_offset[0][1] = world_voxels.is_valid() && world_reflections;
	active_ubo_cpu.gi_cascade_scroll_offset[0][2] = float((!quality.screen_ao ? 1 : 0) |
			(!quality.screen_bounce ? 2 : 0) | (!quality.screen_bent_normal ? 4 : 0) |
			(!quality.world_bounce ? 8 : 0) | (!quality.voxel_visibility ? 16 : 0) | (!quality.contact_shadows ? 32 : 0));
	{
		const Size2i max_in = rb->get_internal_size();
		const Size2i prev_eff = rb->get_prev_effective_internal_size();
		active_ubo_cpu.prev_depth_scale[0] = float(MAX(prev_eff.x, 1)) / float(MAX(max_in.x, 1));
		active_ubo_cpu.prev_depth_scale[1] = float(MAX(prev_eff.y, 1)) / float(MAX(max_in.y, 1));
	}
	// With a stationary perspective camera, bias (<= 5 cm) plus the 4.6 cm
	// ray cannot reach a previous depth below 12 m from 12.1 m or farther.
	const auto &scene = *p_render_data->scene_data;
	const bool stationary = cam_xform == scene.prev_cam_transform && cam_proj == scene.prev_cam_projection &&
			cam_xform == p_rb_data->screen_history.camera && !p_rb_data->screen_history.projection.is_orthogonal() &&
			Math::abs(active_ubo_cpu.view_to_prev_clip[15]) < 0.003f; // Guard cancellation at large world coordinates.
	active_ubo_cpu.zbin_depth_params[2] = stationary ? 12.1f : 20.0f;
	world_probe_gain = quality.world_bounce ? active_ubo_cpu.gi_params0[0] : 0.0f;

	if (primary_sun_instance.is_valid()) {
		const float *m = active_ubo_cpu.prev_view_proj;
		for (int j = 0; j < 4; j++) {
			active_ubo_cpu.primary_sun_prev_clip_dir[j] =
					m[0 * 4 + j] * sun_dir_to_light.x +
					m[1 * 4 + j] * sun_dir_to_light.y +
					m[2 * 4 + j] * sun_dir_to_light.z;
		}
	}

	const bool shafts = p_has_water && tier >= 1 && medium.extinction[3] && medium.ray_controls[0] > 0 &&
			primary_sun_instance.is_valid() && p_render_data->directional_light_count && sun_dir_to_light.y > 0;
	if (p_has_water && tier >= 1) {
		active_ubo_cpu.water_tier_flags[3] = 1.0f;
		const auto grid = get_viewport_water_height_grid(rb->get_render_target());
		if (grid.texture.is_valid()) {
			current_water_height = RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(grid.texture);
			auto &bounds = active_ubo_cpu.water_height_grid_bounds;
			bounds[0] = grid.origin.x;
			bounds[1] = grid.origin.y;
			bounds[2] = grid.inv_span;
			if (current_water_height.is_valid()) {
				const auto format = RD::get_singleton()->texture_get_format(current_water_height);
				bounds[3] = float(format.width);
				active_ubo_cpu.gi_cascade_scroll_offset[2][1] = float(format.height);
			}
		}
		const int extent = WaterRenderContract::caustic_extent(tier, shafts ? 0 : budget.budget_level);
		if (primary_sun_instance.is_valid() && sun_dir_to_light.y > 0.0f && extent > 0) {
			float controls[4] = {};
			get_water_ray_controls(rb->get_render_target(), controls);
			const float wave_time = controls[1] > 0 || active_ubo_cpu.water_view.ray_controls[1] > 0 ? 0.0f : time;
			if (p_time_water) {
				RD::get_singleton()->capture_timestamp(SNAME("> Water caustics"));
			}
			auto *textures = RendererRD::TextureStorage::get_singleton();
			if (grid.wave_texture.is_valid() && textures->owns_texture(grid.wave_texture)) {
				current_water_wave = textures->texture_get_rd_texture(grid.wave_texture);
				if (current_water_wave.is_valid()) {
					active_ubo_cpu.water_tier_flags[1] += 4.0f;
				}
			}
			RID normals;
			if (grid.ocean_normals.is_valid() && textures->owns_texture(grid.ocean_normals)) {
				normals = textures->texture_get_rd_texture(grid.ocean_normals);
			}
			const bool ocean = normals.is_valid();
			if (!ocean) {
				normals = textures->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_NORMAL);
			}
			const Vector2 center(cam_xform.origin.x, cam_xform.origin.z);
			current_water_caustics = hybrid_gi.project_caustics(rb, p_rb_data->water_caustics, extent, water_textures.detail_atlas,
					sun_dir_to_light, wave_time, ocean ? grid.wind : Vector4(), normals, grid.sea_origin, center);
			if (p_time_water) {
				RD::get_singleton()->capture_timestamp(SNAME("< Water caustics"));
			}
			auto &cp = active_ubo_cpu.water_caustic_params;
			cp[0] = 1.0f / (ocean ? 37.f : 15.48f);
			cp[1] = tier == 3 ? 1.35f : (tier == 2 ? 0.72f : 0.0f);
			cp[2] = 0.18f;
			cp[3] = 1.9f;
			active_ubo_cpu.gi_cascade_scroll_offset[2][2] = float(extent);
			active_ubo_cpu.water_view.ray_controls[2] = sun_dir_to_light.x;
			active_ubo_cpu.water_view.ray_controls[3] = sun_dir_to_light.z;
		}
		if (budget.pyramid.active) {
			auto &refl = p_rb_data->water_reflections;
			const Size2i size = rb->get_internal_size();
			const float scale = quality.water_reflection_scale;
			refl.prepare(rb, Size2i(MAX(1, int(Math::ceil(size.x * scale))), MAX(1, int(Math::ceil(size.y * scale)))), tier);
			active_ubo_cpu.water_reflection_params[0] = 1;
			active_ubo_cpu.water_reflection_params[1] = WaterRenderContract::use_history(p_rb_data->prev_frame_valid, refl.frame, frame) &&
					refl.ray_query == rt_active;
		}
	}
	active_ubo_cpu.water_reflection_params[2] = shafts;
	RD::get_singleton()->buffer_update(unified_params_ubo, 0, sizeof(AngeUnifiedParamsUBO), &active_ubo_cpu);
	if (active_ubo_cpu.water_profile.control[0] > 0.5f) {
		RENDER_TIMESTAMP("Water Near Profile");
		RID profile = hybrid_gi.project_water_profile(unified_params_ubo, near_source, Vector2(cam_xform.origin.x, cam_xform.origin.z),
				medium.ray_controls[1] > 0 ? 0 : time);
		auto *rd = RD::get_singleton();
		rd->buffer_copy(profile, unified_params_ubo, 0, WaterRenderContract::profile_offset, sizeof(WaterNearProfile));
		auto &sky_state = sky.sky_scene_state;
		if (sky_state.uniform_buffer.is_valid() && sky_state.ubo.water_view.profile.control[0] > 0.5f) {
			constexpr uint32_t offset = offsetof(decltype(sky_state.ubo), water_view) + offsetof(WaterViewMedium, profile);
			rd->buffer_copy(profile, sky_state.uniform_buffer, 0, offset, sizeof(WaterNearProfile));
		}
	}
	if (shafts) {
		const RID depth = light_storage->directional_shadow_get_texture();
		const RID atlas = depth.is_valid() ? depth : RendererRD::TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		const bool frozen = medium.ray_controls[1] > 0;
		if (p_time_water) {
			RD::get_singleton()->capture_timestamp(SNAME("> Water shafts"));
		}
		current_water_shafts = hybrid_gi.project_water_shafts(rb, unified_params_ubo, light_storage->get_directional_light_buffer(),
				atlas, scene_shader.shadow_sampler, current_water_caustics, p_render_data->scene_data->get_cam_projection(),
				cam_xform, frozen ? 0 : time, frozen ? 0 : frame % 64, tier);
		if (p_time_water) {
			RD::get_singleton()->capture_timestamp(SNAME("< Water shafts"));
		}
		sky.sky_scene_state.water_shafts = current_water_shafts;
		sky.sky_scene_state.water_caustics = current_water_caustics;
	}
	if (zbin_light_grid.get_fog_count()) {
		RID sky_irradiance;
		Color fog_ambient = flat_ambient;
		if (is_environment(p_render_data->environment)) {
			const auto source = environment_get_ambient_source(p_render_data->environment);
			if (source == RSE::ENV_AMBIENT_SOURCE_SKY || (source == RSE::ENV_AMBIENT_SOURCE_BG && environment_get_background(p_render_data->environment) == RSE::ENV_BG_SKY)) {
				sky_irradiance = RendererRD::PhysicalSkyView::get_singleton()->get_distant_irradiance(environment_get_sky(p_render_data->environment));
				if (sky_irradiance.is_valid()) {
					fog_ambient = Color(0, 0, 0);
				}
			}
		}
		if (sky_irradiance.is_null()) {
			sky_irradiance = RendererRD::TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}
		hybrid_gi.light_local_fog(zbin_light_grid.get_fog_ubo(), zbin_light_grid.get_fog_count(), active_ubo_cpu,
				fog_ambient, sky_irradiance, enable_gi);
	}
	return lights;
}

Rect2i RenderAngeUnified::_separate_translucency_rect(const RenderSceneDataRD &p_scene, Size2i p_size) const {
	const Rect2i full(Point2i(), p_size);
	const Projection projection = p_scene.get_view_projection(0);
	const Transform3D view = p_scene.cam_transform.affine_inverse();
	auto *meshes = RendererRD::MeshStorage::get_singleton();
	Rect2i result;
	for (const auto *surf : render_list[RENDER_LIST_ALPHA_AFTER_DOF].elements) {
		const auto *inst = surf->owner;
		const auto *shader = surf->shader;
		if (!shader || shader->uses_vertex || shader->uses_camera_dependent_vertex() || shader->uses_point_size ||
				shader->uses_particle_trails || inst->data->base_type != RSE::INSTANCE_MESH ||
				(inst->base_flags & (INSTANCE_DATA_FLAG_MULTIMESH | INSTANCE_DATA_FLAG_PARTICLES)) ||
				inst->data->skeleton.is_valid() || inst->mesh_instance.is_valid() || !inst->store_transform_cache ||
				meshes->mesh_get_blend_shape_count(inst->data->base) != 0 ||
				(meshes->mesh_surface_get_format(surf->surface) & RSE::ARRAY_FLAG_USE_DYNAMIC_UPDATE) ||
				!inst->data->aabb.encloses(meshes->mesh_surface_get_aabb(surf->surface))) {
			return full;
		}

		// With positive w, each projected coordinate is bounded by its corner extrema.
		// Clip each padded box before union so disjoint off-screen boxes stay empty.
		Vector2 lo(INFINITY, INFINITY), hi(-INFINITY, -INFINITY);
		for (int i = 0; i < 8; ++i) {
			const Vector3 v = view.xform(inst->transformed_aabb.get_endpoint(i));
			const Vector4 clip = projection.xform(Vector4(v.x, v.y, v.z, 1));
			if (!clip.is_finite() || clip.w <= 1e-4 || clip.z >= clip.w) {
				return full;
			}
			const Vector2 pixel = (Vector2(clip.x, clip.y) / clip.w * 0.5 + Vector2(0.5, 0.5)) * Vector2(p_size);
			if (!pixel.is_finite()) {
				return full;
			}
			lo = lo.min(pixel);
			hi = hi.max(pixel);
		}
		const Point2i begin = Point2i((lo.floor() - Vector2(4, 4)).clamp(Vector2(), Vector2(p_size)));
		const Point2i end = Point2i((hi.ceil() + Vector2(4, 4)).clamp(Vector2(), Vector2(p_size)));
		const Rect2i rect(begin, end - begin);
		if (rect.has_area()) {
			result = result.has_area() ? result.merge(rect) : rect;
		}
	}
	return result;
}

/* Main Scene Render */

// A distance bound is only useful if it can exclude an entire fog path.
real_t RenderAngeUnified::_max_opaque_distance(const Vector3 &p_eye, real_t p_limit) const {
	constexpr real_t margin = 8.0;
	if (!(p_limit > margin) || !p_eye.is_finite()) {
		return Math::INF;
	}
	const real_t limit_sq = (p_limit - margin) * (p_limit - margin);
	real_t max_dist_sq = 0;
	for (const auto *surface : render_list[RENDER_LIST_OPAQUE].elements) {
		const auto *shader = surface->shader;
		const AABB &box = surface->owner->transformed_aabb;
		// uses_camera_dependent_vertex includes skip_vertex_transform and POSITION.
		// Arbitrary vertex displacement can also escape the source bounds.
		if (shader->uses_camera_dependent_vertex() || shader->uses_vertex || shader->writes_depth || !box.is_finite()) {
			return Math::INF;
		}
		const Vector3 farthest = (box.position - p_eye).abs().max((box.get_end() - p_eye).abs());
		const real_t dist_sq = farthest.length_squared();
		if (!(dist_sq <= limit_sq)) {
			return Math::INF;
		}
		max_dist_sq = MAX(max_dist_sq, dist_sq);
	}
	return Math::sqrt(max_dist_sq) + margin;
}

// Clip the box edges against the near plane before perspective division.
static Rect2 add_water_bounds(WaterProjectedArea &area, const AABB &bounds, const Transform3D &view, const Projection &projection) {
	Vector2 lo(1, 1), hi(-1, -1);
	const real_t near_z = -projection.get_z_near();
	for (int edge = 0; edge < 12; ++edge) {
		Vector3 a, b;
		bounds.get_edge(edge, a, b);
		a = view.xform(a);
		b = view.xform(b);
		if (a.z > near_z && b.z > near_z) {
			continue;
		}
		if ((a.z > near_z) != (b.z > near_z)) {
			const Vector3 clipped = a.lerp(b, (near_z - a.z) / (b.z - a.z));
			if (a.z > near_z) {
				a = clipped;
			} else {
				b = clipped;
			}
		}
		for (const Vector3 &v : { a, b }) {
			const Vector3 ndc = projection.xform(v);
			lo = lo.min(Vector2(ndc.x, ndc.y));
			hi = hi.max(Vector2(ndc.x, ndc.y));
		}
	}
	area.add(lo.x, lo.y, hi.x, hi.y);
	return Rect2(lo, hi - lo);
}

// Marker names are shared strings. The viewport marker scopes attribution
// across multiple windows/cameras in the same completed RD frame.
static bool read_water_times(WaterBudgetView &view, double &frame_ms, double &water_ms, double &upper_ms) {
	RD *rd = RD::get_singleton();
	const uint64_t frame = rd->get_captured_timestamps_frame();
	if (view.last_readback == frame) {
		return false;
	}
	view.last_readback = frame;
	uint64_t begin = 0, surface = 0, pyramid = 0, caustics = 0, bound = 0;
	double surface_share = 1.0;
	bool own = false, saw_view = false, saw_surface = false;
	for (uint32_t i = 0, n = rd->get_captured_timestamps_count(); i < n; ++i) {
		const String name = rd->get_captured_timestamp_name(i);
		const uint64_t t = rd->get_captured_timestamp_gpu_time(i);
		if (name.begins_with("Water viewport ")) {
			begin = 0;
			own = name == view.marker;
			saw_view |= own;
			surface = pyramid = caustics = bound = 0;
		} else if (own) {
			if (name == "Water budget frame begin") {
				begin = t;
			} else if (name == "Water budget frame end") {
				frame_ms = WaterRenderContract::viewport_ms(begin, t);
			} else if (name == "> Water containing pass") {
				bound = t;
			} else if (name == "< Water containing pass" && bound && t > bound) {
				upper_ms = double(t - bound) / 1e6;
			} else if (name == "> Water surface" || name.begins_with("> Water mixed ")) {
				surface = t;
				// Recover the submitted frame's share even if visibility has changed.
				surface_share = name == "> Water surface" ? 1.0 : name.trim_prefix("> Water mixed ").to_float();
			} else if (name == "> Water opaque pyramid") {
				pyramid = t;
			} else if (name == "< Water opaque pyramid" && pyramid && t >= pyramid) {
				water_ms += double(t - pyramid) / 1e6;
			} else if (name == "> Water caustics" || name == "> Water shafts" || name == "> Water acceleration structures") {
				caustics = t;
			} else if ((name == "< Water caustics" || name == "< Water shafts" || name == "< Water acceleration structures") && caustics && t >= caustics) {
				water_ms += double(t - caustics) / 1e6;
			} else if (name == "< Water surface" && surface && t > surface) {
				const double pass_ms = double(t - surface) / 1e6;
				upper_ms = water_ms + pass_ms;
				water_ms += pass_ms * surface_share;
				saw_surface = true;
			}
		}
	}
	if (!saw_surface) {
		// The containing pass bounds the surface from above. Include the
		// independently measured pyramid; never use this bound to degrade.
		if (upper_ms > 0) {
			upper_ms += water_ms;
		}
		water_ms = 0;
	}
	return saw_view && frame_ms > 0;
}

static void dispatch_air_jobs(const HalfResAirJob (&jobs)[3]) {
	RD *rd = RD::get_singleton();
	auto dispatch = [&](RD::ComputeListID list, const auto &pass) {
		rd->compute_list_bind_compute_pipeline(list, pass.pipeline);
		rd->compute_list_bind_uniform_set(list, pass.uniform_set, 0);
		if (pass.push_bytes) {
			rd->compute_list_set_push_constant(list, pass.push, pass.push_bytes);
		}
		if (pass.indirect_buf.is_valid()) {
			rd->compute_list_dispatch_indirect(list, pass.indirect_buf, pass.indirect_offset);
		} else {
			rd->compute_list_dispatch_threads(list, pass.extent.x, pass.extent.y, 1);
		}
	};
	auto reproject = [&](RD::ComputeListID list, const HalfResAirJob &job) {
		rd->compute_list_bind_compute_pipeline(list, job.temporal_pipeline);
		rd->compute_list_bind_uniform_set(list, job.temporal_set, 0);
		rd->compute_list_dispatch_threads(list, job.temporal_extent.x, job.temporal_extent.y, 1);
	};

	static const bool profile = OS::get_singleton()->get_environment("ANGE_GPU_PASS_PROFILE") == "1";
	if (profile) {
		for (const HalfResAirJob &job : jobs) {
			if (!job.valid()) {
				continue;
			}
			rd->capture_timestamp(job.begin_label);
			// Separate lists give each pass a timestamp and the same RDG dependencies as a barrier.
			if (job.pre.pipeline.is_valid()) {
				RENDER_TIMESTAMP(String(job.ts_tag) + " Classify");
				dispatch(rd->compute_list_begin(), job.pre);
				rd->compute_list_end();
			}
			RENDER_TIMESTAMP(String(job.ts_tag) + " March");
			dispatch(rd->compute_list_begin(), job.march);
			rd->compute_list_end();
			if (job.post.pipeline.is_valid()) {
				RENDER_TIMESTAMP(String(job.ts_tag) + " Virga");
				dispatch(rd->compute_list_begin(), job.post);
				rd->compute_list_end();
			}
			RENDER_TIMESTAMP(String(job.ts_tag) + " Reproject");
			reproject(rd->compute_list_begin(), job);
			rd->compute_list_end();
			rd->capture_timestamp(job.end_label);
		}
		return;
	}

	// Run tiny tile-classification passes first (e.g. Cloud Classify) so all heavy
	// marches (Cloud, Shaft, LocalFog) overlap in the same wave without stalling
	// Cloud behind LocalFog on the pre-pass barrier.
	RENDER_TIMESTAMP("Unified Air March");
	RD::ComputeListID list = rd->compute_list_begin();
	bool has_pre = false, has_post = false;
	for (const HalfResAirJob &job : jobs) {
		if (!job.valid()) {
			continue;
		}
		if (job.pre.pipeline.is_valid()) {
			dispatch(list, job.pre);
			has_pre = true;
		}
		has_post |= job.post.pipeline.is_valid();
	}
	if (has_pre) {
		rd->compute_list_add_barrier(list);
	}
	for (const HalfResAirJob &job : jobs) {
		if (job.valid()) {
			dispatch(list, job.march);
		}
	}
	if (has_post) {
		rd->compute_list_add_barrier(list);
		for (const HalfResAirJob &job : jobs) {
			if (job.valid() && job.post.pipeline.is_valid()) {
				dispatch(list, job.post);
			}
		}
	}
	rd->compute_list_end();
	RENDER_TIMESTAMP("Unified Air Reproject");
	list = rd->compute_list_begin();
	for (const HalfResAirJob &job : jobs) {
		if (job.valid()) {
			reproject(list, job);
		}
	}
	rd->compute_list_end();
}

void RenderAngeUnified::_set_spatial_fog_specialization(SceneShaderAngeUnified::ShaderSpecialization &r_spec, RID p_environment) const {
	if (!is_environment(p_environment) || !environment_get_fog_enabled(p_environment)) {
		r_spec.disable_fog = true;
		r_spec.use_fog_aerial_perspective = false;
		r_spec.use_fog_sun_scatter = false;
		r_spec.use_fog_height_density = false;
		r_spec.use_depth_fog = false;
	} else {
		r_spec.disable_fog = false;
		r_spec.use_fog_aerial_perspective = environment_get_fog_aerial_perspective(p_environment) > 0.0;
		r_spec.use_fog_sun_scatter = environment_get_fog_sun_scatter(p_environment) > 0.001;
		r_spec.use_fog_height_density = std::abs(environment_get_fog_height_density(p_environment)) >= 0.0001;
		r_spec.use_depth_fog = environment_get_fog_mode(p_environment) == RSE::EnvironmentFogMode::ENV_FOG_MODE_DEPTH;
	}
}

void RenderAngeUnified::_render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) {
	struct ActiveRenderDataReset {
		const RenderDataRD *&slot;
		~ActiveRenderDataReset() { slot = nullptr; }
	} active_render_data_reset{ active_render_data };

	LocalVector<GeometryInstanceSurfaceDataCache *> generated_surfaces;
	struct GeneratedSurfaceReturn {
		RenderAngeUnified &renderer;
		LocalVector<GeometryInstanceSurfaceDataCache *> &surfaces;
		~GeneratedSurfaceReturn() {
			if (!surfaces.is_empty()) {
				renderer.render_list[RENDER_LIST_OPAQUE].clear();
				renderer.render_list[RENDER_LIST_CUSTOM_FORWARD].clear();
				renderer.render_list[RENDER_LIST_ALPHA].clear();
				renderer.render_list[RENDER_LIST_ALPHA_AFTER_DOF].clear();
			}
			for (auto *surface : surfaces) {
				const Error returned = RendererRD::ParticlesStorage::get_singleton()->particles_external_surface_release(surface->external_surface);
				CRASH_COND(returned != OK);
				renderer.geometry_instance_surface_alloc.free(surface);
			}
		}
	} generated_surface_return{ *this, generated_surfaces };

	_ensure_3d_resources();
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	ERR_FAIL_NULL(p_render_data);
	if (!RenderDataRD::admission_succeeded(p_render_data->admit_camera_status())) {
		ERR_PRINT("External render packet has no admitted camera source.");
		return;
	}
	if (p_render_data->packet_identity.external && !p_render_data->previous_camera_source_admitted()) {
		ERR_PRINT("External render packet has no admitted previous camera source.");
		p_render_data->retire_packet();
		return;
	}
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());

	Ref<RenderBufferDataAngeUnified> rb_data;
	if (rb->has_custom_data(RB_SCOPE_ANGE_UNIFIED)) {
		rb_data = rb->get_custom_data(RB_SCOPE_ANGE_UNIFIED);
	}

	rb->set_separate_translucency_active(false);
	rb->set_velocity_static_cleared(false);
	rb->set_reactive_mask_empty(false);
	const bool is_reflection_probe = p_render_data->reflection_probe.is_valid();
	if (is_reflection_probe) {
		directional_cache.invalidate();
	}
	// DRS can cover the effective image without clearing the entire backing texture.
	const bool full_region = p_render_data->render_region == Rect2i() || p_render_data->render_region == Rect2i(Point2i(), rb->get_internal_size());
	const bool cache_clears = full_region && p_render_data->compositor.is_null();
	const bool is_multiview = rb->get_view_count() > 1;
	const auto volumetric = RendererEnvironmentStorage::get_singleton()->environment_get_volumetric_light(p_render_data->environment);
	const bool ultra = !is_reflection_probe && volumetric.quality >= 3;
	const uint64_t frame = RSG::rasterizer->get_frame_number();

	if (!is_reflection_probe && rb_data.is_valid()) {
		const bool dense = ultra && volumetric.mode == 2;
		if (volumetric.mode != NearVolumetricFog::mode(rb.ptr()) || dense != NearVolumetricFog::ultra(rb.ptr())) {
			rb_data->fog_history = {};
		}
		NearVolumetricFog::configure(rb.ptr(), volumetric.mode, dense);
	}
	_update_vrs(rb);

	bool has_override_velocity = false;
	RID render_target = rb->get_render_target();
	if (render_target.is_valid()) {
		has_override_velocity = texture_storage->render_target_get_override_velocity(render_target).is_valid();
	}
	const bool using_debug_mvs = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_MOTION_VECTORS;
	const RSE::ViewportScaling3DMode scaling_mode = rb->get_scaling_3d_mode();
	const bool using_engine_taau = !is_reflection_probe && (rb->uses_mobile_temporal_upscaler() || rb->get_use_taa());
	if (!using_engine_taau && !is_reflection_probe && p_render_data->scene_data->view_count == 1 && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
		last_external_reactive_fb_format = RD::INVALID_FORMAT_ID;
	}
	const bool ce_needs_mvs = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_MOTION_VECTORS);
	const bool motion_blur_active = !is_reflection_probe && rb->get_postfx().motion_blur && _debug_draw_can_use_effects(get_debug_draw_mode());
	const bool motion_vectors_required = !is_reflection_probe && (motion_blur_active || has_override_velocity || using_debug_mvs || using_engine_taau || ce_needs_mvs);
	p_render_data->scene_data->calculate_motion_vectors = motion_vectors_required;

	p_render_data->scene_data->directional_light_count = 0;
	p_render_data->scene_data->opaque_prepass_threshold = 0.0f;

	Size2i screen_size;
	bool reverse_cull = p_render_data->scene_data->cam_transform.basis.determinant() < 0;
	RendererRD::MaterialStorage::Samplers samplers;
	const RSE::ViewportMSAA msaa = rb->get_msaa_3d();
	const bool use_msaa = msaa != RSE::VIEWPORT_MSAA_DISABLED;
	const bool hw_depth_input = SceneShaderAngeUnified::use_hw_depth_input() && !use_msaa && !is_reflection_probe;

	const auto quality = RendererEnvironmentStorage::get_singleton()->environment_get_unified_lighting(p_render_data->environment);
	const uint32_t shadow_types = (uint32_t(quality.directional_shadows) << RSE::LIGHT_DIRECTIONAL) |
			(uint32_t(quality.local_shadows) << RSE::LIGHT_OMNI) | (uint32_t(quality.local_shadows) << RSE::LIGHT_SPOT) |
			(uint32_t(quality.local_shadows && quality.area_shadows) << RSE::LIGHT_AREA);
	bool using_shadows = true;
	if (is_reflection_probe) {
		if (!RSG::light_storage->reflection_probe_renders_shadows(light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe))) {
			using_shadows = false;
		}
	} else {
		light_storage->update_reflection_probe_buffer(p_render_data, *p_render_data->reflection_probes, p_render_data->scene_data->cam_transform.affine_inverse(), p_render_data->environment);
	}

	// Pre-populate directional shadow atlas rects before update_light_buffers so even Frame 0 shadow_matrix1..4 are exact:
	for (int i = 0; i < p_render_data->render_shadow_count; i++) {
		RID li = p_render_data->render_shadows[i].light;
		RID base = light_storage->light_instance_get_base_light(li);
		if (light_storage->light_get_type(base) != RSE::LIGHT_DIRECTIONAL) {
			continue;
		}
		int pass = p_render_data->render_shadows[i].pass;
		if (light_storage->light_instance_get_shadow_pass(li) != get_scene_pass()) {
			light_storage->light_instance_set_directional_rect(li, light_storage->get_directional_shadow_rect());
			light_storage->directional_shadow_increase_current_light();
			light_storage->light_instance_set_shadow_pass(li, get_scene_pass());
		}
		Rect2i atlas_rect = light_storage->light_instance_get_directional_rect(li);
		RSE::LightDirectionalShadowMode smode = light_storage->light_directional_get_shadow_mode(base);
		if (smode == RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_4_SPLITS) {
			atlas_rect.size.width /= 2;
			atlas_rect.size.height /= 2;
			if (pass == 1) {
				atlas_rect.position.x += atlas_rect.size.width;
			} else if (pass == 2) {
				atlas_rect.position.y += atlas_rect.size.height;
			} else if (pass == 3) {
				atlas_rect.position += atlas_rect.size;
			}
		} else if (smode == RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_2_SPLITS) {
			atlas_rect.size.height /= 2;
			if (pass != 0) {
				atlas_rect.position.y += atlas_rect.size.height;
			}
		}
		float dir_sz = MAX(1.0f, float(light_storage->directional_shadow_get_size()));
		light_storage->light_instance_set_directional_shadow_atlas_rect(li, pass, Rect2(Vector2(atlas_rect.position) / dir_sz, Vector2(atlas_rect.size) / dir_sz));
	}

	uint32_t directional_light_count = 0;
	uint32_t positional_light_count = 0;
	forward_id_storage_unified->light_pass++;
	light_storage->update_light_buffers(p_render_data, *p_render_data->lights, p_render_data->scene_data->cam_transform, p_render_data->shadow_atlas, using_shadows, directional_light_count, positional_light_count, p_render_data->directional_light_soft_shadows, shadow_types);
	const RendererViewport::Viewport *src_vp = (RSG::viewport && p_render_data->source_viewport.is_valid()) ? RSG::viewport->viewport_owner.get_or_null(p_render_data->source_viewport) : nullptr;
	const RID src_scenario = src_vp ? src_vp->scenario : RID();
	texture_storage->update_decal_buffer(*p_render_data->decals, p_render_data->scene_data->cam_transform, p_render_data->source_viewport, src_scenario, p_render_data->reflection_probe.is_valid());
	p_render_data->directional_light_count = directional_light_count;

	_setup_lightmaps(p_render_data, *p_render_data->lightmaps, p_render_data->scene_data->cam_transform);

	if (p_render_data->render_info) {
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME] = p_render_data->instances->size();
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_OBJECTS_IN_FRAME] = p_render_data->instances->size();
	}

	RID reflection_fb;
	if (is_reflection_probe) {
		uint32_t res = light_storage->reflection_probe_instance_get_resolution(p_render_data->reflection_probe);
		screen_size = Size2i(res, res);
		reflection_fb = light_storage->reflection_probe_instance_get_framebuffer(p_render_data->reflection_probe, p_render_data->reflection_probe_pass);
		if (light_storage->reflection_probe_is_interior(light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe))) {
			p_render_data->environment = RID();
		}
		reverse_cull = true;
		samplers = RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default();
		global_pipeline_data_required.use_reflection_probes = true;
	} else if (rb_data.is_valid()) {
		screen_size = rb->get_effective_internal_size();
		rb_data->ensure_allocated(rb->get_base_data_format());
		// Reject discontinuous views before GI, depth reprojection and the local TAAU.
		const auto &camera = p_render_data->scene_data->cam_transform;
		const auto &previous = rb_data->screen_history.camera;
		if (rb_data->prev_frame_valid && (p_render_data->scene_data->cam_projection != p_render_data->scene_data->prev_cam_projection || previous.origin.distance_to(camera.origin) > MAX(real_t(1), rb_data->sdsm.depths.x * 0.5) || previous.basis.get_column(2).dot(camera.basis.get_column(2)) < 0.94 || previous.basis.get_column(0).dot(camera.basis.get_column(0)) < 0.94)) {
			rb_data->prev_frame_valid = false;
			rb_data->screen_history.valid = false;
			rb_data->screen_history.cache.produced_depth = RID();
			rb_data->screen_history.cache.produced_exposure = RID();
		}
		rb_data->curr_depth_ping = rb_data->prev_frame_valid ? (1u - rb_data->last_valid_depth_ping) : 0u;
		if (hw_depth_input) {
			rb_data->sync_depth_ping(rb_data->curr_depth_ping);
		}
		samplers = rb->get_samplers();
	} else {
		ERR_FAIL();
	}

	if (render_target.is_valid()) {
		texture_storage->render_target_set_subsampled_allowed(render_target, false);
	}
	if (p_render_data->scene_data->view_count > 1) {
		global_pipeline_data_required.use_multiview = true;
	}

	if (rb_data.is_valid() && motion_vectors_required && !has_override_velocity) {
		if (!cache_clears || !rb->has_velocity_buffer(false)) {
			rb_data->velocity_static_cleared = false;
		}
		rb->ensure_velocity();
	}

	p_render_data->scene_data->emissive_exposure_normalization = -1.0f;
	_setup_environment(p_render_data, is_reflection_probe, screen_size, screen_size, p_default_bg_color, false);
	_update_render_base_uniform_set();

	// Sky setup & Radiance buffers:
	RID radiance_texture;
	const bool screen_clouds = !is_reflection_probe && !is_multiview && !p_render_data->transparent_bg &&
			HemioctCloudCache::texture(p_render_data->environment).is_valid() &&
			RendererEnvironmentStorage::get_singleton()->environment_get_cloud_plate(p_render_data->environment).wind.w > 0;
	bool draw_sky = false;
	bool draw_sky_fog_only = false;
	Color flat_background;
	const bool camera_in_water = !is_reflection_probe && get_viewport_water_medium(rb->get_render_target()).optics.extinction[3] > 0.0f;
	const float inverse_luminance_multiplier = 1.0f / rb->get_luminance_multiplier();
	const float sky_luminance_multiplier = inverse_luminance_multiplier;
	float sky_brightness_multiplier = 1.0f;

	Color clear_color = p_default_bg_color;
	Color flat_reflection(0, 0, 0);
	bool load_color = false;
	bool copy_canvas = false;
	bool use_ambient_cubemap = false;
	bool use_reflection_cubemap = false;

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW) {
		scene_shader.ensure_overdraw_material();
		clear_color = Color(0, 0, 0, 1);
	} else if (is_environment(p_render_data->environment)) {
		RSE::EnvironmentAmbientSource ambient_source = environment_get_ambient_source(p_render_data->environment);
		RSE::EnvironmentBG bg_mode = environment_get_background(p_render_data->environment);
		float bg_energy_multiplier = environment_get_bg_energy_multiplier(p_render_data->environment) * environment_get_bg_intensity(p_render_data->environment);
		RSE::EnvironmentReflectionSource reflection_source = environment_get_reflection_source(p_render_data->environment);
		use_ambient_cubemap = (ambient_source == RSE::ENV_AMBIENT_SOURCE_BG && bg_mode == RSE::ENV_BG_SKY) || ambient_source == RSE::ENV_AMBIENT_SOURCE_SKY;
		use_reflection_cubemap = (reflection_source == RSE::ENV_REFLECTION_SOURCE_BG && bg_mode == RSE::ENV_BG_SKY) || reflection_source == RSE::ENV_REFLECTION_SOURCE_SKY;

		if (p_render_data->camera_attributes.is_valid()) {
			bg_energy_multiplier *= RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
		}

		switch (bg_mode) {
			case RSE::ENV_BG_CLEAR_COLOR:
			case RSE::ENV_BG_COLOR: {
				clear_color = bg_mode == RSE::ENV_BG_CLEAR_COLOR ? p_default_bg_color : environment_get_bg_color(p_render_data->environment);
				if (RendererRD::ExposureHistogram::display_texture(rb).is_valid() || (!p_render_data->transparent_bg && (camera_in_water || NearVolumetricFog::mode(rb.ptr()) == 2 || environment_get_fog_enabled(p_render_data->environment) || RendererEnvironmentStorage::get_singleton()->environment_get_height_fog_data(p_render_data->environment).control[3] > 0.0f))) {
					draw_sky_fog_only = true;
					flat_background = clear_color.srgb_to_linear();
					flat_background.a = p_render_data->transparent_bg ? -1.0f : 1.0f;
				}
				clear_color = clear_color.srgb_to_linear();
				clear_color.r *= bg_energy_multiplier;
				clear_color.g *= bg_energy_multiplier;
				clear_color.b *= bg_energy_multiplier;
				if (reflection_source == RSE::ENV_REFLECTION_SOURCE_BG) {
					flat_reflection = clear_color;
				}
			} break;
			case RSE::ENV_BG_SKY: {
				draw_sky = !p_render_data->transparent_bg;
			} break;
			case RSE::ENV_BG_CANVAS: {
				if (rb_data.is_valid()) {
					copy_canvas = true;
				}
			} break;
			case RSE::ENV_BG_KEEP: {
				load_color = true;
			} break;
			default:
				break;
		}

		if (draw_sky || draw_sky_fog_only || RendererEnvironmentStorage::get_singleton()->environment_get_height_fog_data(p_render_data->environment).source[3] > 0.0f || (reflection_source == RSE::ENV_REFLECTION_SOURCE_BG && bg_mode == RSE::ENV_BG_SKY) || reflection_source == RSE::ENV_REFLECTION_SOURCE_SKY || ambient_source == RSE::ENV_AMBIENT_SOURCE_SKY) {
			RENDER_TIMESTAMP("Unified Sky & CloudCache");
			sky.setup_sky(p_render_data, screen_size, screen_clouds);
			sky_brightness_multiplier *= bg_energy_multiplier;
			RID sky_rid = environment_get_sky(p_render_data->environment);
			if (sky_rid.is_valid()) {
				sky.update_radiance_buffers(rb, p_render_data->environment, p_render_data->scene_data->cam_transform.origin, time, sky_luminance_multiplier, sky_brightness_multiplier);
				radiance_texture = sky.sky_get_radiance_texture_rd(sky_rid);
			} else {
				draw_sky = false;
			}
			if (draw_sky || draw_sky_fog_only) {
				sky.update_res_buffers(rb, p_render_data->environment, time, sky_luminance_multiplier, sky_brightness_multiplier);
			}
		}

		if (bg_mode != RSE::ENV_BG_CLEAR_COLOR && bg_mode != RSE::ENV_BG_COLOR) {
			clear_color = clear_color.srgb_to_linear();
		}
		if (!is_reflection_probe && !draw_sky && !draw_sky_fog_only &&
				bool(RendererEnvironmentStorage::get_singleton()->environment_get_postfx_state(p_render_data->environment).get("working_acescg", false))) {
			const float r = clear_color.r, g = clear_color.g, b = clear_color.b;
			clear_color.r = MAX(0.613097f * r + 0.339523f * g + 0.047379f * b, 0.0f);
			clear_color.g = MAX(0.070194f * r + 0.916354f * g + 0.013452f * b, 0.0f);
			clear_color.b = MAX(0.020616f * r + 0.109570f * g + 0.869815f * b, 0.0f);
		}
	} else {
		clear_color = p_default_bg_color.srgb_to_linear();
		if (!is_reflection_probe) {
			flat_reflection = clear_color;
		}
	}

	RENDER_TIMESTAMP("Unified PreOpaque");
	_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE, p_render_data);
	RENDER_TIMESTAMP("Unified AerialPerspective");
	aerial_perspective.prepare(p_render_data);
	p_render_data->scene_data->aerial_perspective_parameters = aerial_perspective.get_parameters();
	const bool ce_has_pre_transparent = _has_compositor_effect(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT, p_render_data);
	const bool request_fog = !is_reflection_probe && (!copy_canvas || !is_multiview) && ce_has_pre_transparent &&
			_compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_POST_OPAQUE_FOG, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT);
	// The inline transport integrates the air interval beyond the water exit.
	// Applying post-opaque air fog would cover the submerged segment a second time.
	const bool prepare_deferred_fog = request_fog && !camera_in_water && RendererRD::MobileFog::can_defer(p_render_data);
	if (prepare_deferred_fog) {
		scene_shader.enable_deferred_fog_shader_group(is_multiview);
	}

	// Fill lists: RENDER_LIST_OPAQUE (Subpass 0 G-Buffer), RENDER_LIST_CUSTOM_FORWARD (Subpass 2), RENDER_LIST_ALPHA (Subpass 2)
	_fill_render_list(RENDER_LIST_OPAQUE, p_render_data, is_reflection_probe || use_msaa ? PASS_MODE_COLOR : PASS_MODE_GBUFFER, false, prepare_deferred_fog, &generated_surfaces);
	bool has_late_particle_depth_phase = false;
	if (!is_reflection_probe && rb.is_valid()) {
		RendererRD::ParticlesStorage *ps = RendererRD::ParticlesStorage::get_singleton();
		RendererRD::ParticlesCollisionSceneRD *collision_scene = ps ? ps->get_collision_scene_rd() : nullptr;
		const RID scene_viewport = _resolve_scene_viewport(p_render_data);
		const bool has_late_transparent_depth_phase = GDExtensionDeviceExit::has_active_late_transparent_depth_phase(RD::get_singleton(), scene_viewport);
		if (has_late_transparent_depth_phase ||
				(collision_scene && collision_scene->has_pending_depth_snapshot_request(scene_viewport, frame))) {
			has_late_particle_depth_phase = true;
			// On MSAA, dispatch_late_particle_collision_phase needs a 1x resolved depth copy
			// (RB_TEX_BACK_DEPTH). On non-MSAA, it samples RB_TEX_DEPTH directly (with cached
			// depth slice for D24S8/D32S8) into the collision snapshot without paying for a
			// redundant full-res RB_TEX_BACK_DEPTH copy pass.
			if (use_msaa) {
				scene_state.used_depth_texture = true;
			}
		}
		if (ps && p_render_data->instances && has_late_transparent_depth_phase) {
			bool ext_screen_tex = false;
			bool ext_depth_tex = false;
			for (uint32_t i = 0; i < p_render_data->instances->size() && (!ext_screen_tex || !ext_depth_tex); ++i) {
				const GeometryInstanceAngeUnified *uinst = static_cast<const GeometryInstanceAngeUnified *>((*p_render_data->instances)[i]);
				if (uinst && uinst->surface_caches == nullptr && uinst->data && uinst->data->base_type == RSE::INSTANCE_PARTICLES) {
					ps->particles_external_query_owner_framebuffer_reads(uinst->data->base, ext_screen_tex, ext_depth_tex);
				}
			}
			if (ext_screen_tex) {
				scene_state.used_screen_texture = true;
			}
			if (ext_depth_tex) {
				scene_state.used_depth_texture = true;
			}
		}
	}
	render_list[RENDER_LIST_OPAQUE].sort_gbuffer_solid_first();
	render_list[RENDER_LIST_CUSTOM_FORWARD].sort_by_key();
	render_list[RENDER_LIST_ALPHA].sort_by_reverse_depth_and_priority();
	render_list[RENDER_LIST_ALPHA_AFTER_DOF].sort_by_reverse_depth_and_priority();
	auto &alpha_elements = render_list[RENDER_LIST_ALPHA].elements;
	uint32_t water_count = 0;
	LocalVector<WaterDraw> water_draws;
	bool has_early_water = false;
	bool has_shaded_water = false;
	bool full_water_hiz = false;
	bool water_pyramid = false;
	bool lake_found = false, lake_conflict = false;
	float lake_y = 0.0f;
	uint32_t lake_layers = UINT32_MAX;
	RID lake_reflection;
	RID water_reflection_resolved, water_scene_color_full, water_reflection_guide;
	water_area.clear();
	if (!is_reflection_probe && !use_msaa && !is_multiview) {
		const Transform3D view = p_render_data->scene_data->cam_transform.affine_inverse();
		bool has_water = false;
		for (const auto *surface : alpha_elements) {
			// Water and subsequent alpha draws share binding 44. User texelFetch
			// can address any mip regardless of the linear sampler's LOD clamp.
			full_water_hiz |= surface->shader->uses_water_linear_depth;
			if (!surface->shader->single_layer_water) {
				continue;
			}
			has_water = true;
			has_early_water |= surface->shader->water_early_z;
			has_shaded_water |= surface->owner->instance_count != 0 && !surface->shader->unshaded;
			if (surface->material->lake_ppr) {
				const AABB local = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_aabb(surface->surface);
				const AABB bounds = surface->owner->transform.xform(local);
				const float y = bounds.get_center().y;
				lake_conflict |= bounds.size.y > 0.05f || (lake_found && Math::abs(y - lake_y) > 0.05f);
				lake_conflict |= lake_found && lake_layers != surface->material->lake_layers;
				lake_layers = surface->material->lake_layers;
				lake_found = true;
				lake_y = y;
			}
			const Rect2 projected = add_water_bounds(water_area, surface->owner->transformed_aabb, view, p_render_data->scene_data->cam_projection);
			// The stable partition below retains these indices within the water prefix.
			water_draws.push_back({ water_draws.size(), projected, false, false });
		}
		if (has_water) {
			auto *begin = alpha_elements.ptr();
			water_count = std::stable_partition(begin, begin + alpha_elements.size(),
								  [](const auto *item) { return item->shader->single_layer_water; }) -
					begin;
		}
	}
	{
		// Additive blending is commutative: within maximal contiguous runs of additive
		// external particle surfaces sharing render_priority and half-res eligibility
		// (without depth write, screen-texture reads, or stencil), group by (shader, material, mesh)
		// without disturbing depth ordering of any alpha-blended surface or the leading water prefix.
		auto is_commutative_additive_external = [](const GeometryInstanceSurfaceDataCache *p_el) -> bool {
			if (!p_el || p_el->external_surface_index == UINT32_MAX || !p_el->shader) {
				return false;
			}
			if (p_el->shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_ADD) {
				return false;
			}
			if (p_el->shader->depth_draw == SceneShaderAngeUnified::ShaderData::DEPTH_DRAW_ALWAYS ||
					p_el->shader->uses_screen_texture ||
					p_el->shader->stencil_enabled ||
					(p_el->flags & (GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE | GeometryInstanceSurfaceDataCache::FLAG_USES_STENCIL))) {
				return false;
			}
			return true;
		};
		auto &alpha_list = render_list[RENDER_LIST_ALPHA];
		const uint32_t alpha_count = alpha_list.has_external_surfaces ? alpha_list.elements.size() : 0u;
		uint32_t run_start = water_count;
		while (run_start < alpha_count) {
			const GeometryInstanceSurfaceDataCache *first = alpha_list.elements[run_start];
			if (!is_commutative_additive_external(first)) {
				++run_start;
				continue;
			}
			const uint64_t run_priority = first->sort.priority;
			const bool run_half_res = _is_half_res_alpha_surface(first);
			uint32_t run_end = run_start + 1u;
			while (run_end < alpha_count) {
				const GeometryInstanceSurfaceDataCache *cand = alpha_list.elements[run_end];
				if (!is_commutative_additive_external(cand) ||
						cand->sort.priority != run_priority ||
						_is_half_res_alpha_surface(cand) != run_half_res) {
					break;
				}
				++run_end;
			}
			if (run_end - run_start > 1u) {
				alpha_list.sort_by_key_range(run_start, run_end - run_start);
			}
			run_start = run_end;
		}
	}

	uint32_t rt_count = 0;
	bool measure_water = false;
	if (!is_reflection_probe && rb_data.is_valid()) {
		auto &view = rb_data->water_budget;
		const double size = double(screen_size.x) * screen_size.y;
		const double pixels = water_area.fraction() * size;
		double frame_ms = 0, water_ms = 0, upper_ms = 0;
		const bool eligible = water_count && !use_msaa && !is_multiview;
		const auto &caps = RD::get_singleton()->get_device_capabilities();
		const bool timestamp_capable = caps.device_family != RDD::DEVICE_VULKAN || caps.draw_timestamps;
		const bool cut = !rb_data->prev_frame_valid;
		const bool timed = timestamp_capable && eligible && !cut && quality.resolved_water_tier() >= 1 && pixels >= 256;
		const bool completed = timed && read_water_times(view, frame_ms, water_ms, upper_ms);
		rb_data->draw_budget = view.update(render_target, pixels, size, eligible, quality.resolved_water_tier(),
				cut, quality.water_budget_frame_ms, quality.water_budget_target_ms, frame_ms, water_ms, upper_ms, completed);
		if (cut && view.last_readback != UINT64_MAX) {
			// Results for this viewport can still be in flight from the previous
			// camera. Only time steady frames tagged with the current view.
			view.marker = "Water viewport " + itos(render_target.get_id()) + "/" + itos(frame);
		}
		water_pyramid = WaterRenderContract::reflect(rb_data->draw_budget.pyramid.active, quality.resolved_water_tier(), water_count);
		if (!water_pyramid && rb->has_texture(SNAME("ange_water_refraction"), SNAME("scene_color_full"))) {
			rb->clear_context(SNAME("ange_water_refraction"));
		}
		// Scope the pair to this viewport. Device presentation and the gap to
		// the next frame (e.g. a 30 Hz Metal drawable) are outside the bracket.
		measure_water = timed;
		if (measure_water || (water_count && RSG::utilities->capturing_timestamps)) {
			RD::get_singleton()->capture_timestamp(view.marker);
		}
		if (measure_water) {
			RD::get_singleton()->capture_timestamp(SNAME("Water budget frame begin"));
		}
		if (water_pyramid && WaterRenderContract::ray_query(hybrid_gi.supports_water_rt(), quality.resolved_water_tier(), quality.water_ray_query, water_count, rb_data->draw_budget.budget_level)) {
			const bool profile = measure_water || RSG::utilities->capturing_timestamps;
			if (profile) {
				RD::get_singleton()->capture_timestamp(SNAME("> Water acceleration structures"));
			}
			rt_count = water_rt.build(p_render_data, frame);
			if (profile) {
				RD::get_singleton()->capture_timestamp(SNAME("< Water acceleration structures"));
			}
		}
		if (!rt_count) {
			water_rt.free();
		}
	}

	_fill_instance_data(RENDER_LIST_OPAQUE, 0, -1, true, !(is_reflection_probe || use_msaa));
	_fill_instance_data(RENDER_LIST_CUSTOM_FORWARD);
	_fill_instance_data(RENDER_LIST_ALPHA);
	_fill_instance_data(RENDER_LIST_ALPHA_AFTER_DOF);
	if (scene_state.used_lightmap) {
		global_pipeline_data_required.use_lightmaps = true;
	}

	_update_dirty_geometry_pipelines();

	// Execute PVSC Virtual Shadows + Local Light Shadows + Z-Bin Light Grid + Hybrid GI Compute!
	if (p_render_data->render_sdfgi_region_count > 0 && !is_reflection_probe) {
		RENDER_TIMESTAMP("World Voxel Boundary");
		RID ambient_map = radiance_texture.is_valid() ? radiance_texture : texture_storage->texture_rd_get_default(is_using_radiance_octmap_array() ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		RID next_map;
		if (is_environment(p_render_data->environment) && environment_get_sky(p_render_data->environment).is_valid()) {
			next_map = sky.sky_get_next_radiance_texture_rd(environment_get_sky(p_render_data->environment), false);
		}
		if (world_voxels.is_allocated()) {
			world_voxels.update_boundary(scene_state.uniform_buffers._get(0u), ambient_map, next_map.is_valid() ? next_map : ambient_map);
		}
	}
	RENDER_TIMESTAMP("Unified: Shadows & GI");
	// Retain the already allocated full chain while visible water uses the
	// fused route. GI can keep its inputs without reallocating on recovery.
	const bool keep_water_layout = water_count && quality.resolved_water_tier() >= 1 && rb_data.is_valid() &&
			rb_data->screen_history.cache.water_layout;
	const TileLightFeatures tile_lights = _build_unified_lighting_and_shadows(p_render_data, rb_data, is_reflection_probe, p_default_bg_color, quality.sky_reflections ? flat_reflection : Color(), water_pyramid || keep_water_layout,
			!use_msaa && !is_multiview && (water_count > 0 || camera_in_water), measure_water || RSG::utilities->capturing_timestamps);

	RENDER_TIMESTAMP("Unified NearVolumetricFog");
	if (!is_reflection_probe && rb_data.is_valid() && NearVolumetricFog::mode(rb.ptr())) {
		NearVolumetricFog::Inputs inputs{ zbin_light_grid, hybrid_gi.get_irradiance_l0_texture(), current_screen_gi.quarter_depth, current_prev_depth_tex };
		near_fog.dispatch(p_render_data, rb_data->fog_history, inputs, active_ubo_cpu, time, frame);
	}
	SceneShaderAngeUnified::ShaderSpecialization base_specialization = scene_shader.default_specialization;
	{
		base_specialization.use_directional_soft_shadows = p_render_data->directional_light_count > 0 ? p_render_data->directional_light_soft_shadows : false;
		base_specialization.directional_lights = SceneShaderAngeUnified::shader_count_for(p_render_data->directional_light_count);
		base_specialization.at_most_two_shadow_cascades = light_storage->directional_shadows_use_at_most_two_cascades(p_render_data->directional_light_count);
		base_specialization.directional_light_blend_splits = light_storage->get_directional_light_blend_splits(p_render_data->directional_light_count);

		_set_spatial_fog_specialization(base_specialization, p_render_data->environment);

		base_specialization.scene_use_ambient_cubemap = use_ambient_cubemap;
		base_specialization.scene_use_reflection_cubemap = quality.sky_reflections && use_reflection_cubemap;
		base_specialization.scene_roughness_limiter_enabled = rb.is_valid() && screen_space_roughness_limiter_is_active();
		base_specialization.luminance_multiplier = rb.is_valid() ? rb->get_luminance_multiplier() : 1.0f;
	}

	uint32_t base_forward_features = 0u;
	{
		// Probe captures bypass the grid builder, but can still render paired shadows.
		if (tile_lights.punctual_shadows || (using_shadows && quality.local_shadows && (is_reflection_probe || rb_data.is_null()))) {
			base_forward_features |= SceneShaderAngeUnified::FWD_PUNCTUAL_SHADOWS;
		}
		const uint32_t gi_disable_mask_fwd = uint32_t(active_ubo_cpu.gi_cascade_scroll_offset[0][2]);
		if (active_ubo_cpu.water_view.extinction[3] != 0.0f || active_ubo_cpu.water_reflection_params[3] > 0.0f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_CAMERA_WATER;
			if (active_ubo_cpu.water_reflection_params[2] > 0.5f) {
				base_forward_features |= SceneShaderAngeUnified::FWD_WATER_SHAFTS_PRECOMPUTED;
			}
		}
		if (active_ubo_cpu.capsule_and_zbin_counts[0] > 0u) {
			base_forward_features |= SceneShaderAngeUnified::FWD_CAPSULE_AO;
		}
		if (active_ubo_cpu.gi_sky_ambient_top[3] > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WORLD_GI;
		}
		if (active_ubo_cpu.gi_cascade_scroll_offset[0][0] > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_VOXEL_LOBE_C0;
		}
		if (active_ubo_cpu.gi_sky_ambient_ground[3] > 0.5f && (gi_disable_mask_fwd & 7u) != 7u) {
			base_forward_features |= SceneShaderAngeUnified::FWD_SCREEN_GI;
		}
		if (active_ubo_cpu.gi_cascade_scroll_offset[0][1] >= 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WORLD_REFLECTIONS;
		}
		if (active_ubo_cpu.sdsm_active > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_SDSM_ACTIVE;
		}
		if (gi_disable_mask_fwd == 0u) {
			base_forward_features |= SceneShaderAngeUnified::FWD_NO_DEBUG_DISABLED;
		}
		if (active_ubo_cpu.water_caustic_params[0] > 0.0f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_RECEIVER;
		}
		if (is_reflection_probe && active_ubo_cpu.gi_cascade_scroll_offset[0][0] > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_PROBE_VOXEL_FALLBACK;
		}
		if (active_ubo_cpu.water_reflection_params[0] > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_REFLECTION;
		}
		if ((uint32_t(active_ubo_cpu.water_tier_flags[1]) & 4u) != 0u) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_WAVE_FIELD;
		}
		if (active_ubo_cpu.water_caustic_params[1] > 0.0f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_CAUSTIC_CHROMA;
		}
		if ((uint32_t(active_ubo_cpu.water_tier_flags[1]) & 1u) != 0u) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_REFRACTION_CHROMA;
		}
		if (active_ubo_cpu.water_tier_flags[3] > 0.5f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_WATER_HIGH_TIER;
			if (active_ubo_cpu.water_height_grid_bounds[3] > 0.5f) {
				base_forward_features |= SceneShaderAngeUnified::FWD_WATER_WET;
			}
		}
	}

	p_render_data->scene_data->directional_light_count = p_render_data->directional_light_count;
	_update_render_base_uniform_set();

	// SSCS needs the previous projection in the camera UBO even without a velocity pass.
	const bool use_contact_shadows = quality.contact_shadows && active_ubo_cpu.gi_sky_ambient_ground[3] > 0.5f &&
			!p_render_data->scene_data->cam_projection.is_orthogonal() && !p_render_data->scene_data->prev_cam_projection.is_orthogonal();
	const auto &fx = rb->get_postfx();
	const RendererRD::PostFXTierBudget tier_budget = RendererRD::PostFXTier::budget_for(fx.tier);
	const ViewportPostFX::Upscaler eff_upscaler = (fx.upscaler == ViewportPostFX::AUTO && fx.profile == ViewportPostFX::AAA)
			? tier_budget.auto_upscaler
			: fx.upscaler;
	const bool temporal_normals = using_engine_taau &&
			eff_upscaler != ViewportPostFX::SGSR2 &&
			eff_upscaler != ViewportPostFX::FSR2 &&
			eff_upscaler != ViewportPostFX::ASR &&
			eff_upscaler != ViewportPostFX::METALFX &&
			(fx.profile == ViewportPostFX::AAA || fx.upscaler != ViewportPostFX::AUTO);
	const bool compact_export = !is_reflection_probe && (scene_state.need_normal_roughness || temporal_normals);
	RendererEnvironmentStorage::HeightFogData fog;
	bool env_has_legacy_fog = false;
	if (is_environment(p_render_data->environment)) {
		fog = RendererEnvironmentStorage::get_singleton()->environment_get_height_fog_data(p_render_data->environment);
		env_has_legacy_fog = environment_get_fog_enabled(p_render_data->environment);
	}
	const bool tile_camera_water_active = camera_in_water || active_ubo_cpu.water_view.extinction[3] != 0.0f || active_ubo_cpu.water_reflection_params[3] != 0.0f;
	const bool tile_fog_active = NearVolumetricFog::mode(rb.ptr()) != 0 ||
			p_render_data->scene_data->aerial_perspective_parameters.x > 0.0f ||
			p_render_data->scene_data->aerial_perspective_parameters.y > 0.0f ||
			p_render_data->scene_data->aerial_perspective_parameters.z > 0.0f ||
			fog.options[2] > 0.0f || fog.options[1] > 0.0f || env_has_legacy_fog;
	const bool split_tile_eligible = !is_reflection_probe && !use_msaa && !is_multiview &&
			!prepare_deferred_fog && !p_render_data->transparent_bg &&
			!gbuffer_has_fractional_alpha && !tile_lights.has_negative_light;
	AngeGpuDriverQuirks::TileFogComposeMode tile_fog_mode = AngeGpuDriverQuirks::TILE_FOG_INLINE;
	if (split_tile_eligible && (tile_fog_active || tile_camera_water_active)) {
		AngeGpuDriverQuirks::TileFogComposeMode chosen = driver_quirks.choose_tile_fog_mode(tile_camera_water_active);
		// Transient lit_color subpass cannot preserve a pre-loaded canvas background on attachment 0.
		if (chosen == AngeGpuDriverQuirks::TILE_FOG_TRANSIENT_SUBPASS && (load_color || copy_canvas)) {
			chosen = AngeGpuDriverQuirks::TILE_FOG_INLINE;
		}
		tile_fog_mode = chosen;
	}
	const bool deferred_tile_fog = (tile_fog_mode != AngeGpuDriverQuirks::TILE_FOG_INLINE);
	p_render_data->scene_data->dual_source_fog = deferred_tile_fog;
	p_render_data->scene_data->calculate_motion_vectors = motion_vectors_required || use_contact_shadows;
	_setup_environment(p_render_data, is_reflection_probe, screen_size, screen_size, p_default_bg_color, rb.is_valid(), false, radiance_texture, !is_reflection_probe);
	if (is_environment(p_render_data->environment)) {
		if (fog.options[2] > 0.0f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_NATIVE_HEIGHT_FOG;
		}
		float cap_data[4] = {};
		float cap_fallback[4] = {};
		if (sky.sky_get_capture_sampling(environment_get_sky(p_render_data->environment), false, cap_data, cap_fallback) && cap_data[0] != 0.0f) {
			base_forward_features |= SceneShaderAngeUnified::FWD_SKY_CAPTURE_BLEND;
		}
	}
	if (p_render_data->scene_data->aerial_perspective_parameters.x > 0.0f || p_render_data->scene_data->aerial_perspective_parameters.y > 0.0f) {
		base_forward_features |= SceneShaderAngeUnified::FWD_AERIAL_PERSPECTIVE;
	}

	// Shadow and voxel passes can advance the scene UBO ring. Bind the final camera UBO for compositing.
	bool defer_fog = false;
	if (!is_reflection_probe && rb_data.is_valid() && (prepare_deferred_fog || rb->has_texture(SNAME("mobile_fog"), SNAME("mask")))) {
		const RID sky_rid = prepare_deferred_fog && is_environment(p_render_data->environment) ? environment_get_sky(p_render_data->environment) : RID();
		const RID next_radiance = sky_rid.is_valid() ? sky.sky_get_next_radiance_texture_rd(sky_rid, false) : RID();
		defer_fog = mobile_fog.prepare(p_render_data, prepare_deferred_fog, radiance_texture, next_radiance, aerial_perspective.get_texture(0), aerial_perspective.get_texture(1), is_using_radiance_octmap_array(), get_roughness_layers(), rb->get_luminance_multiplier());
	}

	const bool ce_has_post_transparent = _has_compositor_effect(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_TRANSPARENT, p_render_data);
	const bool msaa_dof = use_msaa && !is_reflection_probe && !p_render_data->transparent_bg && RSG::camera_attributes->camera_attributes_uses_dof(p_render_data->camera_attributes);
	const bool msaa_gi = use_msaa && !is_reflection_probe && !is_multiview && (quality.screen_ao || quality.screen_bounce || quality.screen_bent_normal || quality.world_bounce || world_voxels.wants_reflections(quality.world_reflections));
	const bool shafts = !is_reflection_probe && !is_multiview && !p_render_data->transparent_bg &&
			p_render_data->directional_light_count > 0 && active_ubo_cpu.fog_terrain_heights[2] > 0 &&
			RendererEnvironmentStorage::get_singleton()->environment_get_volumetric_light(p_render_data->environment).mode > 0;
	const bool local_volumes = !is_reflection_probe && !is_multiview && zbin_light_grid.get_fog_count() > 0;
	const bool screen_air = screen_clouds || local_volumes || shafts;
	if (!is_reflection_probe) {
		rb_data->set_normal_export(compact_export, scene_state.need_normal_roughness);
		static const bool trace = OS::get_singleton()->get_environment("ANGE_POSTFX_TRACE") == "1";
		if (trace) {
			Array usage;
			for (RID id : { rb_data->gbuf0, rb_data->gbuf1, rb_data->gbuf2 }) {
				usage.push_back(int64_t(RD::get_singleton()->texture_get_format(id).usage_bits));
			}
			rb->set_meta(SNAME("_ange_gbuffer_usage"), usage);
		}
	}
	bool has_after_dof_alpha = !is_reflection_probe && !render_list[RENDER_LIST_ALPHA_AFTER_DOF].elements.is_empty();
	// Check if any external volumetric particle surface is eligible for half-resolution
	// transparent offload (signaled via owner->force_alpha <= 0.55f). Gate on non-TAAU,
	// non-MSAA, single-view, empty render_region, and non-DRS full internal size so
	// half-res depth/composite UV alignment stays exact.
	const bool can_use_half_res_alpha = !using_engine_taau &&
			render_list[RENDER_LIST_ALPHA].has_external_surfaces &&
			!is_reflection_probe && !is_multiview && !use_msaa &&
			rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED &&
			rb_data.is_valid() && p_render_data->scene_data->view_count == 1 &&
			p_render_data->render_region == Rect2() &&
			!rb->is_dynamic_resolution_active() &&
			screen_size == rb->get_internal_size();
	bool has_half_res_external_alpha = false;
	if (can_use_half_res_alpha) {
		RendererRD::ParticlesStorage *ps = RendererRD::ParticlesStorage::get_singleton();
		const uint32_t alpha_count = render_list[RENDER_LIST_ALPHA].elements.size();
		for (uint32_t ai = water_count; ai < alpha_count; ++ai) {
			const GeometryInstanceSurfaceDataCache *el = render_list[RENDER_LIST_ALPHA].elements[ai];
			if (!_is_half_res_alpha_surface(el)) {
				continue;
			}
			// Skip dormant external particle emitters so zero-live volumetric emitters do not
			// needlessly split the mobile TBDR render pass.
			if (el->owner && el->owner->instance_count == 0 &&
					el->external_surface.get_profile() != RendererRD::ExternalOutputConfig::INDEXED_144) {
				continue;
			}
			if ((el->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE) &&
					ps && !el->external_surface.is_empty() && el->owner && el->owner->data &&
					el->owner->data->base_type == RSE::INSTANCE_PARTICLES) {
				bool ext_screen_tex = false;
				bool ext_depth_tex = false;
				ps->particles_external_query_owner_framebuffer_reads(el->owner->data->base, ext_screen_tex, ext_depth_tex);
				if (!ext_depth_tex) {
					continue;
				}
			}
			has_half_res_external_alpha = true;
			break;
		}
	}
	// Keep scene_state.used_depth_texture separate from has_half_res_external_alpha and
	// has_late_particle_depth_phase so non-MSAA standalone color-only half-res composite and
	// late particle collision depth snapshots can sample RB_TEX_DEPTH directly without paying
	// for an extra full-resolution RB_TEX_BACK_DEPTH copy pass.
	const bool other_split = screen_air || scene_state.used_lake || scene_state.used_linear_hiz || compact_export || using_engine_taau || ce_has_pre_transparent || scene_state.used_screen_texture || scene_state.used_depth_texture || has_half_res_external_alpha || has_late_particle_depth_phase || msaa_dof || (msaa_gi && scene_state.has_depth_writing_alpha);

	const bool override_depth = use_msaa && render_target.is_valid() && texture_storage->render_target_get_override_depth(render_target).is_valid();
	const bool resolve_depth = use_msaa && !is_reflection_probe &&
			(shafts || scene_state.used_linear_hiz || motion_blur_active || using_engine_taau || msaa_gi || msaa_dof || scene_state.used_depth_texture || override_depth || _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH)) &&
			RD::get_singleton()->has_feature(RD::SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE);
	// GI consumes last frame's depth before the next opaque pass. On native resolve hardware it can
	// reuse the attachment unless pre-transparent effects or transparency can change it or the presentation target is external.
	const bool copy_depth = !is_reflection_probe && (scene_state.used_linear_hiz || scene_state.used_depth_texture || msaa_dof || (using_engine_taau && use_msaa && !resolve_depth) || (msaa_gi && (!resolve_depth || ce_has_pre_transparent || scene_state.has_depth_writing_alpha || override_depth)));

	const bool use_flora_tile_vis = rb_data.is_valid() && !copy_canvas && RendererRD::FloraTileVis::is_supported(rb, is_reflection_probe, use_msaa);
	const bool flora_desktop_compute = use_flora_tile_vis && rb->is_flora_desktop_tile_compute();
	// The fused pass can read GBufDepth on tile. Custom-forward and Flora write only
	// HardwareDepth; sample their complete depth on the split pyramid path.
	const bool fused_water_layout = water_count && !hw_depth_input && !other_split && !flora_desktop_compute;
	const bool water_input = fused_water_layout && !water_pyramid;
	const bool separate_transparents = !is_reflection_probe && (other_split || water_pyramid || (water_count && !water_input));
	// Water writes hardware Z. Keep its opaque input separate from the writable attachment
	// and from final temporal depth when late writes can refresh the R32F history.
	const bool snapshot_water = water_count && !water_input;
	const bool copy_water_depth = snapshot_water && (hw_depth_input || using_engine_taau || use_flora_tile_vis || !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty());
	RID water_depth_snapshot;
	if (snapshot_water) {
		if (copy_water_depth) {
			water_depth_snapshot = rb->create_texture(SNAME("ange_unified_gbuf"), rb_data->curr_depth_ping ? SNAME("depth_1") : SNAME("depth_0"),
					RD::DATA_FORMAT_R32_SFLOAT, RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT);
		} else {
			water_depth_snapshot = rb_data->gbuf_depth[rb_data->curr_depth_ping];
		}
	}
	// GBufDepth stores gl_FragCoord.z, even if an opaque shader overrides DEPTH.
	// The split pass has a 1e-5 margin, but the exact subpass comparison can
	// reject two distinct R32F depths that tie in a D24 hardware depth test.
	bool water_early_z = false;
	bool water_subpass_early_z = false;
	if (has_early_water && (water_input || water_pyramid)) {
		const RD::DataFormat format = RD::get_singleton()->texture_get_format(rb->get_depth_texture()).format;
		const bool float_depth = format == RD::DATA_FORMAT_D32_SFLOAT_S8_UINT || format == RD::DATA_FORMAT_D32_SFLOAT;
		water_subpass_early_z = fused_water_layout && float_depth && !scene_state.has_custom_gbuffer_depth;
		water_early_z = water_pyramid && (float_depth || format == RD::DATA_FORMAT_D24_UNORM_S8_UINT) &&
				(copy_water_depth || (!scene_state.has_custom_gbuffer_depth && !ce_has_pre_transparent));
		if (water_early_z || water_subpass_early_z) {
			const int early_group = scene_shader.use_fp16 ? SceneShaderAngeUnified::SHADER_GROUP_WATER_EARLY_Z_FP16 : SceneShaderAngeUnified::SHADER_GROUP_WATER_EARLY_Z_FP32;
			for (uint32_t i = 0; i < water_count; i++) {
				if (alpha_elements[i]->shader->version.is_valid()) {
					scene_shader.shader.version_enable_group(alpha_elements[i]->shader->version, early_group);
				}
			}
		}
	}
	if (fused_water_layout || water_pyramid || (camera_in_water && water_count && !is_multiview)) {
		const int water_group = scene_shader.use_fp16 ? SceneShaderAngeUnified::SHADER_GROUP_WATER_FP16 : SceneShaderAngeUnified::SHADER_GROUP_WATER_FP32;
		for (uint32_t i = 0; i < water_count; i++) {
			if (alpha_elements[i]->shader->version.is_valid()) {
				scene_shader.shader.version_enable_group(alpha_elements[i]->shader->version, water_group);
			}
		}
	}
	const bool flora_has_velocity = use_flora_tile_vis && motion_vectors_required && !has_override_velocity;
	// A transient attachment cannot provide history, cross-pass transparency, post-AA,
	// a compositor input, or an MSAA resolve. Decide before any framebuffer is selected.
	const bool screen_gi = quality.screen_ao || quality.screen_bounce || quality.screen_bent_normal ||
			quality.world_bounce || world_voxels.wants_reflections(quality.world_reflections);
	const Dictionary &post_state = RendererEnvironmentStorage::get_singleton()->environment_get_postfx_state(p_render_data->environment);
	const bool post_neighborhood = motion_blur_active || bool(post_state.get("local", false)) || float(post_state.get("sharpen_strength", 0)) > 0 ||
			float(post_state.get("halation", 0)) > 0 || float(post_state.get("lens_flare_intensity", 0)) > 0 ||
			float(post_state.get("lens_chromatic_aberration", 0)) > 0 || Math::abs(float(post_state.get("lens_distortion", 0))) > 1e-6f ||
			float(post_state.get("film_grain_intensity", 0)) > 0 || bool(post_state.get("lens_vignette_physical", false));
	// PowerVR (ImgTec) Vulkan drivers silently drop the final subpass color write when
	// Tonemap is merged into the main render pass. Fall back to a separate post-process
	// and tonemap pass on ImgTec, matching the FloraTileVis workaround.
	// Also cap the fused main multipass FB at 8 color attachments (Metal MAX_COLOR_ATTACHMENT_COUNT
	// and RD clear-flag limit); dropping optional tile_output falls back cleanly to the separate
	// tonemap pass so Metal keeps Apple Tile Imageblock fusion active for FloraSubpassResolve.
	const uint32_t main_pass_base_color_count = 4u + (hw_depth_input ? 0u : 1u) +
			(use_flora_tile_vis ? (1u + (flora_has_velocity && !flora_desktop_compute ? 1u : 0u)) : 0u) +
			(compact_export ? 1u : 0u);
	const bool tile_output = RD::get_singleton()->get_device_vendor_name() != "ImgTec" &&
			main_pass_base_color_count < 8u &&
			!is_reflection_probe && !is_multiview && !use_msaa && !load_color &&
			!copy_canvas && !defer_fog && !flora_desktop_compute && !motion_vectors_required &&
			!separate_transparents && !has_after_dof_alpha && !screen_gi && !scene_state.used_screen_texture &&
			!scene_state.used_depth_texture && !p_render_data->compositor.is_valid() &&
			get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DISABLED &&
			rb->get_screen_space_aa() == RSE::VIEWPORT_SCREEN_SPACE_AA_DISABLED &&
			rb->get_effective_internal_size() == rb->get_target_size() &&
			!rb->is_dynamic_resolution_active() &&
			scaling_mode == RSE::VIEWPORT_SCALING_3D_MODE_OFF &&
			(p_render_data->render_region == Rect2i() || p_render_data->render_region == Rect2i(Point2i(), rb->get_target_size())) &&
			texture_storage->render_target_get_msaa(render_target) == RSE::VIEWPORT_MSAA_DISABLED &&
			!RSG::camera_attributes->camera_attributes_uses_dof(p_render_data->camera_attributes) &&
			!RSG::camera_attributes->camera_attributes_uses_auto_exposure(p_render_data->camera_attributes) &&
			!post_neighborhood && RendererRD::ExposureHistogram::display_texture(rb).is_null() &&
			(!p_render_data->environment.is_valid() || !environment_get_glow_enabled(p_render_data->environment));
	// No stencil producer exists before the pre-transparent callback unless
	// a surface or Flora uses it. Callbacks may pass stencil to one another.
	const bool uses_stencil = use_flora_tile_vis || (using_engine_taau && use_msaa && rb->has_flora_translucent()) ||
			scene_state.used_opaque_stencil || scene_state.has_alpha_stencil || scene_state.has_sep_trans_stencil ||
			override_depth || (ce_has_pre_transparent && ce_has_post_transparent);
	const uint32_t stencil_flags = uses_stencil ? 0u : uint32_t(RD::DRAW_IGNORE_STENCIL);
	const bool late_depth_writes = water_count || scene_state.has_depth_writing_alpha || scene_state.has_depth_writing_custom_forward ||
			use_flora_tile_vis || (compact_export && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty());
	const RID tile_target = tile_output ? texture_storage->render_target_get_rd_texture(render_target) : RID();
	if (tile_output && rb_data->sdsm.requested) {
		// Sample the previous frame's GBufDepth before the fused pass. Reading it after
		// the pass corrupted output tile rows on Adreno 830. A view reset this frame sets
		// next_sample_frame = frame, which skips depth rendered from the old view.
		rb_data->sdsm.requested = false;
		if (rb_data->sdsm.last_view_frame == frame && frame > rb_data->sdsm.next_sample_frame) {
			_sample_shadow_depths(rb_data, p_render_data->scene_data->get_cam_projection(), frame);
		}
	}
	// Tile output invalidates SSCS/GI history. The next frame starts on ping 0,
	// so keep ping 1 for a possible temporal transition. Tile SDSM samples the
	// preceding ping only when frame > next_sample_frame (a reset skips it).
	const bool discard_tile_depth = tile_output && !using_engine_taau && rb_data->curr_depth_ping == 0 &&
			(rb_data->sdsm.last_view_frame != frame || frame < rb_data->sdsm.next_sample_frame);
	// Sample the current ping before the legacy temporal path refreshes it from final hardware Z.
	const bool sample_opaque_depth = !is_reflection_probe && !use_msaa && rb_data->sdsm.requested &&
			rb_data->sdsm.last_view_frame == frame && !rb_data->sdsm.pending && frame >= rb_data->sdsm.next_sample_frame && !is_multiview;
	const bool discard_replaced_depth = using_engine_taau && !use_msaa && late_depth_writes && full_region &&
			screen_size == rb->get_internal_size() && !sample_opaque_depth;
	// With no later depth consumer RDG has no same-frame dependency to keep history alive.
	const bool preserve_main_depth = hw_depth_input && !discard_tile_depth && !sample_opaque_depth && !motion_vectors_required &&
			!separate_transparents && !has_after_dof_alpha && !flora_desktop_compute && !scene_state.used_depth_texture &&
			!p_render_data->compositor.is_valid() && !RSG::camera_attributes->camera_attributes_uses_dof(p_render_data->camera_attributes);
	bool velocity_cleared_by_flora_subpass = false;
	bool has_alpha = !render_list[RENDER_LIST_ALPHA].elements.is_empty();
	const bool prepare_external_color = !is_reflection_probe && p_render_data->scene_data->view_count == 1 && p_render_data->get_native_camera_source().is_valid();
	auto prepare_external_list = [&](RenderListType p_list, PassMode p_mode, RD::FramebufferFormatID p_fmt, uint32_t p_subpass, bool p_defer_fog, bool p_write_reactive, uint32_t p_start = 0u) {
		if (!prepare_external_color || !render_list[p_list].has_external_surfaces) {
			return;
		}
		const uint32_t total = render_list[p_list].elements.size();
		if (p_start >= total) {
			return;
		}
		RenderListParameters prep_params(render_list[p_list].elements.ptr() + p_start, render_list[p_list].element_info.ptr() + p_start, total - p_start, reverse_cull, p_mode, RID(), base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, p_start, !is_reflection_probe);
		prep_params.defer_opaque_fog = p_defer_fog;
		prep_params.write_reactive = p_write_reactive;
		prep_params.allow_reflection_probes = quality.local_reflections && !is_reflection_probe;
		prep_params.forward_features = base_forward_features;
		prep_params.framebuffer_format = p_fmt;
		prep_params.subpass = p_subpass;
		if (_select_native_pass(p_mode, prep_params.view_count, p_defer_fog, p_fmt, p_subpass, prep_params.native_pass, p_write_reactive)) {
			prep_params.external_prepared_render_data = p_render_data;
			_prepare_external_color(prep_params);
		}
	};

	RenderPassUsetKey main_rp_base_key;
	_build_base_render_pass_uset_key(main_rp_base_key, scene_shader.default_shader_rd, RENDER_LIST_OPAQUE, p_render_data, is_multiview, radiance_texture, samplers, true, 0u, false);
	const RID main_rp_dsh_tex = main_rp_base_key.dsh_tex;
	const RID main_rp_def_depth = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
	auto resolve_main_rp_uset = [&](RID p_shader_rd, RenderListType p_list, bool p_use_dir_shadow) -> RID {
		if (scene_state.instance_buffer[p_list].get_size(0u) == 0u) {
			scene_state.instance_buffer[p_list].set_storage_size(0u, instance_buffer_min_elements(p_list) * sizeof(SceneState::InstanceData));
			scene_state.instance_buffer[p_list].prepare_for_upload();
		}
		RenderPassUsetKey key = main_rp_base_key;
		key.shader_rd = p_shader_rd;
		key.inst_buf = scene_state.instance_buffer[p_list]._get(0u);
		key.dsh_tex = p_use_dir_shadow ? main_rp_dsh_tex : main_rp_def_depth;
		if (!p_use_dir_shadow) {
			key.dsh_tiles = shadow_tiles.fallback;
			key.dsh_minmax = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}
		uint32_t bh = hash_murmur3_one_64(p_shader_rd.get_id());
		bh = hash_murmur3_one_32((uint32_t(p_list) << 8) | (p_use_dir_shadow ? 0x80u : 0u), bh);
		bh = hash_murmur3_one_64(key.scene_ubo.get_id(), bh);
		const uint32_t bucket = hash_fmix32(bh) & (RP_USET_MEMO_HASH_BUCKETS - 1u);
		return _resolve_cached_render_pass_uset(key, bucket, samplers);
	};

	auto has_translucent_flora = [&]() {
		return (use_flora_tile_vis || (using_engine_taau && use_msaa && rb->get_flora_subpass_resolve_callback().is_valid())) && rb->has_flora_translucent();
	};
	// Vulkan draw queries can both complete during binning on tile GPUs.
	// Bracket the submitted pass so tile shading and stores are included.
	const auto &timing_caps = RD::get_singleton()->get_device_capabilities();
	const bool vulkan_tile = timing_caps.device_family == RDD::DEVICE_VULKAN &&
			RD::get_singleton()->get_device_type() != RenderingDeviceEnums::DEVICE_TYPE_DISCRETE_GPU;
	const bool inline_water_timing = timing_caps.draw_timestamps && !vulkan_tile;
	const bool time_alpha_pass = !inline_water_timing && separate_transparents && water_count &&
			(measure_water || RSG::utilities->capturing_timestamps);
	auto water_timestamp = [&](const String &label) {
		if (measure_water && !RSG::utilities->capturing_timestamps) {
			RD::get_singleton()->capture_timestamp(label);
		}
		RENDER_TIMESTAMP(label);
	};
	RD::FramebufferFormatID fused_format = 0;
	int fused_subpass = -1;
	bool strictly_submerged = false;
	if (camera_in_water && !is_multiview) {
		const float *wl = active_ubo_cpu.water_view.waterline;
		const float wl_min = MIN(MIN(wl[0], wl[1]), MIN(wl[2], wl[3]));
		const float wl_max = MAX(MAX(wl[0], wl[1]), MAX(wl[2], wl[3]));
		const float wl_margin = MAX(0.05f, 0.25f * (wl_max - wl_min));
		const float wl_wave_pad = active_ubo_cpu.water_profile.control[0] > 0.5f ? (Math::abs(active_ubo_cpu.water_profile.control[1]) + 0.05f) : 0.0f;
		strictly_submerged = wl_max + wl_wave_pad < -wl_margin;
	}
	const bool capture_vfx_frag_ts_base = prepare_external_color &&
			!is_reflection_probe && !is_multiview &&
			RD::get_singleton() != nullptr
#ifdef ANDROID_ENABLED
			// 15 Hz cadence on Android (every 4 frames) lets ANGE's governor EMA react
			// to 2K fragment overdraw in ~67ms while cutting timestamp query pairs by 75%.
			&& ((frame % 4u) == 0u)
#endif
			;
	bool wrote_underside_depth = false;
	auto draw_water_prefix = [&](RD::DrawListID p_list, RD::FramebufferFormatID p_format, RenderListParameters &p_params) {
		auto water_params = p_params;
		water_params.water_input = water_input;
		water_params.water_early_z = water_early_z;
		water_params.water_subpass_early_z = water_subpass_early_z;
		water_params.water_quality = water_pyramid ? quality.resolved_water_tier() : 0;
		water_params.water_depth_write = true;
		if (snapshot_water || water_input) {
			const auto *first = alpha_elements[0]->shader;
			const RID shader = water_input ? first->get_shader_variant(first->water_subpass_version(false, water_subpass_early_z), false) : scene_shader.default_shader_rd;
			RenderPassUsetKey key;
			_build_base_render_pass_uset_key(key, shader, RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true, 0, false);
			if (water_input) {
				key.water_input = rb_data->gbuf_depth[rb_data->curr_depth_ping];
			} else if (!water_pyramid) {
				key.water_depth = water_depth_snapshot;
			} else {
				const auto &cache = rb_data->screen_history.cache;
				if (lake_reflection.is_valid()) {
					key.lake_reflection = lake_reflection;
					water_params.lake_ppr = true;
				}
				key.water_depth = cache.produced_depth;
				key.water_hiz = cache.depth_tex[cache.produced_slot];
				key.water_radiance = cache.radiance_tex[cache.produced_slot];
				if (water_reflection_resolved.is_valid()) {
					key.water_reflection_resolved = water_reflection_resolved;
					key.water_reflection_guide = water_reflection_guide;
				}
				key.water_scene_color_full = water_scene_color_full;
			}
			water_params.render_pass_uniform_set = _resolve_cached_render_pass_uset(key, RP_USET_MEMO_WATER_BUCKET, samplers);
			// Soft waterfall particles can reuse the populated linear depth pyramid.
			if (water_pyramid) {
				p_params.render_pass_uniform_set = water_params.render_pass_uniform_set;
			}
		}
		if (water_count > 1 && water_params.water_zbin && water_params.water_zbin->visible_types) {
			_group_water_draws(water_draws, water_params, screen_size);
			water_params.water_draws = water_draws.ptr();
		}
		if (inline_water_timing && (measure_water || RSG::utilities->capturing_timestamps)) {
			RD::get_singleton()->capture_draw_timestamp(SNAME("> Water surface"));
		}
		_render_list(p_list, p_format, &water_params, 0, water_count);
		if (camera_in_water && !is_multiview) {
			// Preserve underside depth for next-frame Hi-Z and shadow receiver culling.
			water_params.water_draws = nullptr;
			water_params.water_underside = true;
			water_params.water_depth_write = strictly_submerged;
			wrote_underside_depth = strictly_submerged;
			water_params.reverse_cull = !water_params.reverse_cull;
			water_params.fused_subpass = -1;
			_render_list(p_list, p_format, &water_params, 0, water_count);
		}
		if (inline_water_timing && (measure_water || RSG::utilities->capturing_timestamps)) {
			RD::get_singleton()->capture_draw_timestamp(SNAME("< Water surface"));
		}
	};
	auto draw_transparents = [&](RD::DrawListID p_list, RD::FramebufferFormatID p_format, uint32_t p_subpass, bool p_refresh_back_buffers = false, uint32_t p_alpha_from = UINT32_MAX, uint32_t p_alpha_to = UINT32_MAX, bool p_draw_water = true, bool p_draw_flora = true) {
		if (has_alpha) {
			RID rp_set = p_refresh_back_buffers
					? _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, is_multiview, radiance_texture, samplers, true)
					: resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_ALPHA, true);
			RenderListParameters params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), render_list[RENDER_LIST_ALPHA].elements.size(), reverse_cull, PASS_MODE_COLOR_TRANSPARENT, rp_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, !is_reflection_probe);
			params.write_reactive = using_engine_taau && p_refresh_back_buffers;
			params.allow_reflection_probes = quality.local_reflections && !is_reflection_probe;
			params.framebuffer_format = p_format;
			params.subpass = p_subpass;
			if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, false, p_format, p_subpass, params.native_pass, params.write_reactive)) {
				params.external_prepared_render_data = p_render_data;
			}
			params.water_zbin = is_reflection_probe ? nullptr : &tile_lights;
			params.fused_format = fused_format;
			params.fused_subpass = fused_subpass;
			params.forward_features = base_forward_features;
			params.base_specialization.use_light_projector = tile_lights.projector;
			params.base_specialization.use_light_soft_shadows = tile_lights.has_light_size;
			params.base_specialization.omni_lights = SceneShaderAngeUnified::shader_count_for(tile_lights.types & 1u);
			params.base_specialization.spot_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 1) & 1u);
			params.base_specialization.area_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 2) & 1u);
			if (p_draw_water && water_count) {
				draw_water_prefix(p_list, p_format, params);
			}
			const uint32_t range_from = (p_alpha_from == UINT32_MAX) ? water_count : p_alpha_from;
			const uint32_t range_to = MIN(uint32_t(params.element_count), p_alpha_to);
			const bool capture_merged_vfx_ts = !p_refresh_back_buffers &&
					capture_vfx_frag_ts_base && render_list[RENDER_LIST_ALPHA].has_external_surfaces &&
					timing_caps.draw_timestamps && !vulkan_tile && p_list != 0 &&
					range_to > range_from;
			if (capture_merged_vfx_ts) {
				RD::get_singleton()->capture_draw_timestamp("ange_vfx_frag_b");
			}
			if (range_to > range_from) {
				_render_list(p_list, p_format, &params, range_from, range_to);
			}
			if (capture_merged_vfx_ts) {
				RD::get_singleton()->capture_draw_timestamp("ange_vfx_frag_e");
			}
		}
		if (p_draw_flora && has_translucent_flora()) {
			// Flora encodes transparent draws as -2 - subpass. A zero list lets the
			// extension open a pass only if it actually has translucent clusters.
			if (p_list == 0) {
				p_format = RD::get_singleton()->framebuffer_get_format(rb_data->get_single_forward_fb(false));
			}
			rb->get_flora_subpass_resolve_callback().call(int64_t(p_list), int64_t(p_format), -2 - int64_t(p_subpass), p_render_data, false, flora_has_velocity);
		}
	};

	if (!is_reflection_probe) {
		RENDER_TIMESTAMP("Unified: GBuffer+TileLight");
	}
	// Retain only the most recent main-view layout, including the actual
	// split/merged subpass choices. Auxiliary viewports have their own buffers.
	SpatialView *spatial_view = !is_reflection_probe && rb_data.is_valid() ? &rb_data->spatial_view : nullptr;
	if (spatial_view) {
		*spatial_view = {};
		spatial_view->scenario = src_scenario;
		if (src_scenario.is_null() && RSG::viewport) {
			// The native camera capture token is optional. Bind the observed
			// layout to its exact render buffers, never a similarly sized view.
			for (const RendererViewport::Viewport *owner : RSG::viewport->active_viewports) {
				if (owner->render_buffers.ptr() == rb.ptr()) {
					spatial_view->scenario = owner->scenario;
					break;
				}
			}
		}
		spatial_view->specialization = base_specialization;
		spatial_view->features = base_forward_features;
		spatial_view->reverse_cull = reverse_cull;
		spatial_view->defer_fog = defer_fog;
	}
	if (is_reflection_probe || use_msaa) {
		// Reflection captures and MSAA viewports use Forward shading.
		RID fb = is_reflection_probe ? reflection_fb : (defer_fog ? mobile_fog.get_framebuffer(rb, resolve_depth) : rb_data->get_single_forward_fb(resolve_depth));
		Vector<Color> clears;
		if (!load_color) {
			Color cc = clear_color * inverse_luminance_multiplier;
			if (!is_reflection_probe) {
				cc.a = 0.0f;
			}
			clears.push_back(cc);
			if (use_msaa && !is_reflection_probe) {
				clears.push_back(cc);
			}
		}
		uint32_t clear_flags = load_color ? RD::DRAW_CLEAR_DEPTH : (RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_DEPTH);
		if (defer_fog) {
			clears.resize(3); // Scene color, fog eligibility and color resolve.
			clears.write[1] = Color(0, 0, 0, 0);
			clear_flags |= RD::DRAW_CLEAR_COLOR_1;
		}
		RD::FramebufferFormatID fb_fmt = RD::get_singleton()->framebuffer_get_format(fb);
		if ((draw_sky || draw_sky_fog_only)) {
			sky.prepare_background_pipeline(p_render_data->environment, fb_fmt, defer_fog ? 1u : 0u);
		}
		if (spatial_view) {
			spatial_view->forward = { fb_fmt };
			if (!separate_transparents) {
				spatial_view->alpha = { fb_fmt, defer_fog ? 1u : 0u };
			}
		}
		if (!is_reflection_probe && p_render_data->scene_data->view_count == 1 && rb.is_valid() && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
			last_external_opaque_fb_format = fb_fmt;
			last_external_opaque_subpass = 0u;
			last_external_opaque_defer_fog = defer_fog;
			if (!separate_transparents) {
				last_external_transparent_fb_format = fb_fmt;
				last_external_transparent_subpass = defer_fog ? 1u : 0u;
			}
		}
		if (prepare_external_color) {
			prepare_external_list(RENDER_LIST_OPAQUE, PASS_MODE_COLOR, fb_fmt, 0u, defer_fog, false);
			prepare_external_list(RENDER_LIST_CUSTOM_FORWARD, PASS_MODE_COLOR, fb_fmt, 0u, defer_fog, false);
			if (!separate_transparents && has_alpha) {
				prepare_external_list(RENDER_LIST_ALPHA, PASS_MODE_COLOR_TRANSPARENT, fb_fmt, defer_fog ? 1u : 0u, false, false, water_count);
			}
		}
		RD::DrawListID dl = RD::get_singleton()->draw_list_begin(fb, clear_flags, clears, 0.0f, 0, p_render_data->render_region);

		if (render_list[RENDER_LIST_OPAQUE].elements.size() > 0) {
			RID rp_set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_OPAQUE, true);
			RenderListParameters params(render_list[RENDER_LIST_OPAQUE].elements.ptr(), render_list[RENDER_LIST_OPAQUE].element_info.ptr(), render_list[RENDER_LIST_OPAQUE].elements.size(), reverse_cull, PASS_MODE_COLOR, rp_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, !is_reflection_probe);
			params.allow_reflection_probes = quality.local_reflections && !is_reflection_probe;
			params.defer_opaque_fog = defer_fog;
			params.forward_features = base_forward_features;
			params.framebuffer_format = fb_fmt;
			params.subpass = 0;
			if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, defer_fog, fb_fmt, 0u, params.native_pass)) {
				params.external_prepared_render_data = p_render_data;
			}
			_render_list(dl, fb_fmt, &params, 0, params.element_count);
		}
		if (render_list[RENDER_LIST_CUSTOM_FORWARD].elements.size() > 0) {
			RID rp_set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_CUSTOM_FORWARD, true);
			RenderListParameters params(render_list[RENDER_LIST_CUSTOM_FORWARD].elements.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].element_info.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].elements.size(), reverse_cull, PASS_MODE_COLOR, rp_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, !is_reflection_probe);
			params.allow_reflection_probes = quality.local_reflections && !is_reflection_probe;
			params.defer_opaque_fog = defer_fog;
			params.forward_features = base_forward_features;
			params.framebuffer_format = fb_fmt;
			params.subpass = 0;
			if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, defer_fog, fb_fmt, 0u, params.native_pass)) {
				params.external_prepared_render_data = p_render_data;
			}
			_render_list(dl, fb_fmt, &params, 0, params.element_count);
		}
		if (defer_fog) {
			dl = RD::get_singleton()->draw_list_switch_to_next_pass();
		}
		if (draw_sky || draw_sky_fog_only) {
			sky.draw_sky(dl, rb, p_render_data->environment, fb, time, inverse_luminance_multiplier, sky_brightness_multiplier, draw_sky_fog_only ? &flat_background : nullptr);
		}
		if (!separate_transparents) {
			draw_transparents(dl, fb_fmt, defer_fog ? 1u : 0u);
		}
		RD::get_singleton()->draw_list_end();
		if (!separate_transparents) {
			dispatch_late_particle_collision_phase(RD::get_singleton(), p_render_data, is_reflection_probe, false);
		}
	} else {
		// Primary Unified On-Chip Multi-Subpass Pipeline (with native 5-subpass FloraTileVis fusion when active):

		RENDER_TIMESTAMP(use_flora_tile_vis && !flora_desktop_compute ? "Unified Main5" : "Unified Main");
		static const bool profile = OS::get_singleton()->get_environment("ANGE_GPU_PASS_PROFILE") == "1";
		const char *pass_profile = use_flora_tile_vis && !flora_desktop_compute ? "UnifiedMain5" : "UnifiedMain";
		if (profile) {
			RD::get_singleton()->capture_timestamp(String(pass_profile) + "/begin");
		}
#if defined(__ANDROID__)
		RRAtlasTrace rr26(RD::get_singleton(), profile || is_reflection_probe || measure_water || RSG::utilities->capturing_timestamps);
#endif
		uint32_t fog_subpass_mode = TILE_FOG_SUBPASS_NONE;
		if (tile_fog_mode == AngeGpuDriverQuirks::TILE_FOG_METAL_FBFETCH) {
			fog_subpass_mode = TILE_FOG_SUBPASS_METAL_FBFETCH;
		} else if (tile_fog_mode == AngeGpuDriverQuirks::TILE_FOG_TRANSIENT_SUBPASS) {
			fog_subpass_mode = TILE_FOG_SUBPASS_TRANSIENT_LIT;
		} else if (tile_fog_mode == AngeGpuDriverQuirks::TILE_FOG_DUAL_SRC && compact_export) {
			fog_subpass_mode = TILE_FOG_SUBPASS_DUAL_SRC;
		}
		// Guard against exceeding 8 color clear attachments on !hw_depth_input + flora + vel + compact + lit_color layouts.
		const uint32_t base_clear_count = main_pass_base_color_count + (tile_output ? 1u : 0u);
		const bool active_deferred_fog = deferred_tile_fog && !(fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT && base_clear_count >= 8u);
		if (!active_deferred_fog) {
			fog_subpass_mode = TILE_FOG_SUBPASS_NONE;
		}
		uint32_t mp_forward_subpass = 0u;
		uint32_t mp_tile_subpass = 0u;
		RID main_fb = rb_data->get_main_multipass_fb(tile_target, use_flora_tile_vis, flora_desktop_compute, flora_has_velocity, fused_water_layout, fog_subpass_mode, &mp_forward_subpass, &mp_tile_subpass);
		RD::FramebufferFormatID main_fb_fmt = RD::get_singleton()->framebuffer_get_format(main_fb);
		if ((draw_sky || draw_sky_fog_only) && !(use_flora_tile_vis && flora_desktop_compute)) {
			sky.prepare_background_pipeline(p_render_data->environment, main_fb_fmt, mp_forward_subpass);
		}
		if (spatial_view) {
			spatial_view->gbuffer = { main_fb_fmt };
			if (!flora_desktop_compute) {
				if (!defer_fog) {
					spatial_view->forward = { main_fb_fmt, mp_forward_subpass };
				}
				if (!separate_transparents) {
					spatial_view->alpha = { main_fb_fmt, mp_forward_subpass };
				}
			}
		}
		if (!flora_desktop_compute) {
			if (!is_reflection_probe && p_render_data->scene_data->view_count == 1 && rb.is_valid() && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
				if (!defer_fog) {
					last_external_opaque_fb_format = main_fb_fmt;
					last_external_opaque_subpass = mp_forward_subpass;
					last_external_opaque_defer_fog = false;
				}
				if (!separate_transparents) {
					last_external_transparent_fb_format = main_fb_fmt;
					last_external_transparent_subpass = mp_forward_subpass;
				}
				// Cache post-transition mobile FB formats (without disabling tile_output
				// for 0-VFX worlds) so 0->N VFX hotfix prewarm warms the exact format used
				// once depth/screen-reading particles flip tile_output/separate_transparents.
				if (!using_engine_taau) {
					const RID sep_fb = rb_data->get_single_forward_fb(resolve_depth);
					last_external_separate_transparent_fb_format = sep_fb.is_valid() ? RD::get_singleton()->framebuffer_get_format(sep_fb) : RD::FramebufferFormatID(RD::INVALID_FORMAT_ID);
#ifdef ANDROID_ENABLED
					if (spatial_view) {
						// Capture this viewport's existing split target even before the
						// first visible surface that needs a depth or screen copy.
						spatial_view->separate_alpha = { last_external_separate_transparent_fb_format };
					}
#endif
				} else {
					last_external_separate_transparent_fb_format = RD::INVALID_FORMAT_ID;
				}
				if (tile_output && !defer_fog) {
					uint32_t non_tile_subpass = 0u;
					const RID non_tile_fb = rb_data->get_main_multipass_fb(RID(), use_flora_tile_vis, flora_desktop_compute, flora_has_velocity, fused_water_layout, fog_subpass_mode, &non_tile_subpass);
					last_external_non_tile_opaque_fb_format = non_tile_fb.is_valid() ? RD::get_singleton()->framebuffer_get_format(non_tile_fb) : RD::FramebufferFormatID(RD::INVALID_FORMAT_ID);
					last_external_non_tile_opaque_subpass = non_tile_subpass;
				} else {
					last_external_non_tile_opaque_fb_format = RD::INVALID_FORMAT_ID;
					last_external_non_tile_opaque_subpass = 0u;
				}
			}
			if (prepare_external_color) {
				if (!defer_fog && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
					prepare_external_list(RENDER_LIST_CUSTOM_FORWARD, PASS_MODE_COLOR, main_fb_fmt, mp_forward_subpass, false, false);
				}
				if (!separate_transparents && has_alpha) {
					prepare_external_list(RENDER_LIST_ALPHA, PASS_MODE_COLOR_TRANSPARENT, main_fb_fmt, mp_forward_subpass, false, false, water_count);
				}
			}
		}

		if (hw_depth_input && copy_canvas && !is_multiview) {
			// The canvas copy shader has one output and cannot bind the G-buffer pipeline format.
			const RID canvas_fb = FramebufferCacheRD::get_singleton()->get_cache(rb->get_internal_texture());
			const RID canvas_tex = texture_storage->render_target_get_rd_texture(render_target);
			const bool hdr_rt = texture_storage->render_target_is_using_hdr(render_target);
			RD::DrawListID canvas_list = RD::get_singleton()->draw_list_begin(canvas_fb, RD::DRAW_IGNORE_COLOR_0, Vector<Color>(), 0.0f, 0, p_render_data->render_region);
			copy_effects->copy_to_drawlist(canvas_list, RD::get_singleton()->framebuffer_get_format(canvas_fb), canvas_tex, !hdr_rt, rb->get_luminance_multiplier());
			RD::get_singleton()->draw_list_end();
			load_color = true;
		}

		Color cc = clear_color * inverse_luminance_multiplier;
		cc.a = 0.0f;
		Vector<Color> clears = {
			cc, // Color 0: SceneColor
			Color(0, 0, 0, 0), // Color 1: GBuf0
			Color(0.5f, 0.5f, 0, 0), // Color 2: GBuf1
			Color(1, 0, 0, 0), // Color 3: GBuf2 (a=0 -> invalid/sky flag!)
		};
		uint32_t clear_flags = (load_color ? 0u : uint32_t(RD::DRAW_CLEAR_COLOR_0)) | RD::DRAW_IGNORE_COLOR_1 | RD::DRAW_IGNORE_COLOR_2 | RD::DRAW_IGNORE_COLOR_3 | RD::DRAW_CLEAR_DEPTH;
		if (!hw_depth_input) {
			clear_flags |= RD::DRAW_CLEAR_COLOR_4;
			clears.push_back(Color(0, 0, 0, 0)); // GBufDepth (Reversed-Z far)
		}
		if (use_flora_tile_vis) {
			clear_flags |= RD::DRAW_CLEAR_STENCIL | (uint32_t(flora_desktop_compute ? RD::DRAW_CLEAR_COLOR_0 : RD::DRAW_IGNORE_COLOR_0) << clears.size());
			clears.push_back(Color(0, 0, 0, 0)); // FloraVisID
			if (flora_has_velocity && !flora_desktop_compute) {
				clear_flags |= uint32_t(RD::DRAW_CLEAR_COLOR_0) << clears.size();
				clears.push_back(Color(-1.0f, -1.0f, 0.0f, 0.0f)); // Velocity static-camera sentinel
			}
		}

		if (compact_export) {
			DEV_ASSERT(clears.size() < 8);
			clear_flags |= uint32_t(RD::DRAW_CLEAR_COLOR_0) << clears.size();
			clears.push_back(Color(0, 0, 0, 0));
		}
		if (tile_output) {
			DEV_ASSERT(clears.size() < 8);
			clear_flags |= uint32_t(RD::DRAW_IGNORE_COLOR_0) << clears.size();
			clears.push_back(Color());
		}
		if (fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT) {
			DEV_ASSERT(clears.size() < 8);
			clear_flags |= uint32_t(RD::DRAW_CLEAR_COLOR_0) << clears.size();
			clears.push_back(Color(0, 0, 0, 0));
		}
		const RID depth_ping = rb_data->get_depth_ping(rb_data->curr_depth_ping);
		const bool discard_gbuf_depth = !hw_depth_input && (discard_tile_depth || discard_replaced_depth);
		if (discard_gbuf_depth) {
			RD::get_singleton()->texture_set_discardable(depth_ping, true);
		}
		if (measure_water && !inline_water_timing && water_input) {
			water_timestamp(SNAME("> Water containing pass"));
		}
		RenderListParameters gbuffer_params(render_list[RENDER_LIST_OPAQUE].elements.ptr(), render_list[RENDER_LIST_OPAQUE].element_info.ptr(), render_list[RENDER_LIST_OPAQUE].elements.size(), reverse_cull, PASS_MODE_GBUFFER, RID(), base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, true);
		gbuffer_params.defer_opaque_fog = defer_fog;
		gbuffer_params.forward_features = base_forward_features;
		gbuffer_params.framebuffer_format = main_fb_fmt;
		gbuffer_params.subpass = 0;
		if (gbuffer_params.element_count) {
			_queue_gbuffer_pipelines(&gbuffer_params);
		}

		const bool coverage_resolve = use_flora_tile_vis && !flora_desktop_compute && rb->get_flora_coverage_resolve_callback().is_valid();
		// Plan once against the real framebuffer. Draw these same keys in render-pass order.
		LocalVector<TilePipelineKey> tile_draws;
		if (render_list[RENDER_LIST_OPAQUE].elements.size() > 0) {
			SceneShaderAngeUnified::ShaderSpecialization tile_spec = base_specialization;
			const uint32_t probe_count = quality.local_reflections ? light_storage->get_reflection_probe_count() : 0;
			tile_spec.reflection_probes = SceneShaderAngeUnified::shader_count_for(probe_count);
			tile_spec.use_light_soft_shadows = tile_lights.has_local_light_size;
			tile_spec.use_light_projector = tile_lights.projector;
			tile_spec.tile_area_shadows = tile_lights.area_shadows;
			// One tile shader covers every light in the grid. Only the presence of each type matters.
			tile_spec.omni_lights = SceneShaderAngeUnified::shader_count_for(tile_lights.tile_types & 1u);
			tile_spec.spot_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.tile_types >> 1) & 1u);
			tile_spec.area_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.tile_types >> 2) & 1u);

			TilePipelineKey tkey;
			tkey.fb_format = main_fb_fmt;
			tkey.subpass = mp_tile_subpass;
			tkey.has_compact_attachment = compact_export;
			// These predicates are uniform across the view. Specializing them keeps unused
			// shadow, atlas and ray-tracing code out of the mobile fragment register allocation.
			// Hardware Early-Stencil (TILE_EARLY_STENCIL) culls covered Flora quads without
			// emitting fragment discard (which inhibits early-Z/stencil on Apple Silicon & Adreno).
			if (get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED) {
				tkey.view_features |= TILE_HAS_FOLIAGE | TILE_HAS_CLEARCOAT | TILE_HAS_CHARACTER;
			} else {
				if (gbuffer_model_mask & SceneShaderAngeUnified::ShaderData::GBUF_MODEL_FOLIAGE) {
					tkey.view_features |= TILE_HAS_FOLIAGE;
				}
				if (gbuffer_model_mask & SceneShaderAngeUnified::ShaderData::GBUF_MODEL_CLEARCOAT) {
					tkey.view_features |= TILE_HAS_CLEARCOAT;
				}
				if (gbuffer_model_mask & SceneShaderAngeUnified::ShaderData::GBUF_MODEL_CHARACTER) {
					tkey.view_features |= TILE_HAS_CHARACTER;
				}
			}
			if (tile_lights.has_directional_shadows) {
				tkey.view_features |= TILE_DIRECTIONAL_SHADOWS;
				if (tile_spec.use_directional_soft_shadows && shadow_minmax.valid) {
					tkey.view_features |= TILE_DIR_SHADOW_MINMAX;
				}
			}
			if (tile_lights.directional_size) {
				tkey.view_features |= TILE_DIRECTIONAL_LIGHT_SIZE;
			}
			if (tile_lights.has_omni_shadows) {
				tkey.view_features |= TILE_OMNI_SHADOWS;
			}
			if (tile_lights.has_spot_shadows) {
				tkey.view_features |= TILE_SPOT_SHADOWS;
			}
			if (tile_lights.check_receiver_mask) {
				tkey.view_features |= TILE_CHECK_RECEIVER_MASK;
			}
			if (tile_lights.punctual_shadows && (tile_spec.omni_lights || tile_spec.spot_lights)) {
				tkey.view_features |= TILE_PUNCTUAL_SHADOWS;
			}
			if (tile_lights.area_texture) {
				tkey.view_features |= TILE_AREA_TEXTURE;
			}
			if (active_ubo_cpu.gi_cascade_scroll_offset[0][1] >= 0.5f) {
				tkey.view_features |= TILE_WORLD_REFLECTIONS;
			}
			const auto *scene = p_render_data->scene_data;
			const bool ortho = scene->cam_projection.is_orthogonal();
			if (ortho) {
				tkey.view_features |= TILE_ORTHO_CAMERA;
			}
			const bool native_height_fog = fog.options[2] > 0.0f;
			const Vector4 &ap = scene->aerial_perspective_parameters;
			const bool aerial = ap.x > 0.0f || ap.y > 0.0f;
			const bool air_debug = ap.z > 0.0f || fog.options[1] > 0.0f;
			if (air_debug) {
				tkey.view_features |= TILE_FOG_DEBUG;
			}
			// Native fog overrides legacy fog even when the native transport is identity.
			if (native_height_fog) {
				tile_spec.disable_fog = true;
			}
			constexpr float ap_start = 100.0f; // native_ap_process_ray
			const float fog_start = native_height_fog ? fog.density[3] : 0.0f;
			const float limit = aerial ? MAX(fog_start, ap_start) : fog_start;
			const real_t max_opaque_dist = !air_debug && !ortho && !is_multiview ? _max_opaque_distance(scene->cam_transform.origin, limit) : Math::INF;
			const bool before_fog = fog_start > 0.0f && max_opaque_dist <= fog_start;
			if ((native_height_fog && !before_fog) || (!is_reflection_probe && NearVolumetricFog::mode(rb.ptr()) != 0)) {
				tkey.view_features |= TILE_NATIVE_HEIGHT_FOG;
			}
			// AP-only composition also converts legacy fog to native transport.
			const bool legacy_fog = aerial && !tile_spec.disable_fog && is_environment(p_render_data->environment) && environment_get_fog_enabled(p_render_data->environment);
			if (aerial && (max_opaque_dist > ap_start || legacy_fog)) {
				tkey.view_features |= TILE_AERIAL_PERSPECTIVE;
			}
			if (use_contact_shadows && tile_lights.has_directional_shadows) {
				tkey.view_features |= TILE_CONTACT_SHADOWS;
			}
			if (active_ubo_cpu.capsule_and_zbin_counts[0] > 0u) {
				tkey.view_features |= TILE_CAPSULE_AO;
			}
			if (coverage_resolve) {
				tkey.view_features |= TILE_EARLY_STENCIL;
			}
			const uint32_t gi_disable_mask = uint32_t(active_ubo_cpu.gi_cascade_scroll_offset[0][2]);
			if (active_ubo_cpu.sdsm_active > 0.5f) {
				tkey.view_features |= TILE_SDSM_ACTIVE;
			}
			if (active_ubo_cpu.gi_sky_ambient_top[3] > 0.5f) {
				tkey.view_features |= TILE_WORLD_GI;
			}
			if (active_ubo_cpu.gi_cascade_scroll_offset[0][0] > 0.5f) {
				tkey.view_features |= TILE_VOXEL_LOBE_C0;
			}
			if (active_ubo_cpu.gi_sky_ambient_ground[3] > 0.5f && (gi_disable_mask & 7u) != 7u) {
				tkey.view_features |= TILE_SCREEN_GI;
			}
			if (gi_disable_mask == 0u) {
				tkey.view_features |= TILE_NO_DEBUG_DISABLED;
			}
			if (bool(post_state.get("working_acescg", false))) {
				tkey.view_features |= TILE_WORKING_ACESCG;
			}
			if (is_environment(p_render_data->environment)) {
				float cap_data[4] = {};
				float cap_fallback[4] = {};
				RID env_sky = environment_get_sky(p_render_data->environment);
				if (sky.sky_get_capture_sampling(env_sky, false, cap_data, cap_fallback) && cap_data[0] != 0.0f) {
					bool need_capture_blend = (cap_data[1] > 0.0f) || (cap_data[2] <= 0.0f);
					if (!need_capture_blend && (uint32_t(cap_data[3]) & 1u) != 0u) {
						Basis old_corr, next_corr;
						sky.sky_get_capture_orientation_corrections(env_sky, environment_get_sky_orientation(p_render_data->environment), old_corr, next_corr);
						need_capture_blend = !old_corr.is_equal_approx(Basis());
					}
					if (need_capture_blend) {
						tkey.view_features |= TILE_SKY_CAPTURE_BLEND;
					}
				}
			}
			if (active_ubo_cpu.water_view.extinction[3] != 0.0f || active_ubo_cpu.water_reflection_params[3] > 0.0f) {
				tkey.view_features |= TILE_CAMERA_WATER;
				if (active_ubo_cpu.water_reflection_params[2] > 0.5f) {
					tkey.view_features |= TILE_WATER_SHAFTS_PRECOMPUTED;
				}
				// A live profile is overwritten by the GPU after upload. Its FFT and wake
				// displacements are not bounded by the CPU's Gerstner amplitude.
				if (strictly_submerged && active_ubo_cpu.water_profile.control[0] < 0.5f) {
					tkey.view_features |= TILE_CAMERA_WATER_SUBMERGED;
				}
			}
			if (active_ubo_cpu.water_caustic_params[0] > 0.0f) {
				tkey.view_features |= TILE_WATER_RECEIVER;
				if ((uint32_t(active_ubo_cpu.water_tier_flags[1]) & 4u) != 0u) {
					tkey.view_features |= TILE_WATER_WAVE_FIELD;
				}
				if (active_ubo_cpu.water_caustic_params[1] > 0.0f) {
					tkey.view_features |= TILE_WATER_CAUSTIC_CHROMA;
				}
			}

			TilePipelineKey fog_key = tkey;
			const bool fog_uses_compose = (fog_subpass_mode == TILE_FOG_SUBPASS_METAL_FBFETCH || fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT);
			if (fog_uses_compose) {
				fog_key.variant = tile_camera_water_active ? TILE_SHADER_FOG_WATER_COMPOSE : TILE_SHADER_FOG_COMPOSE;
				fog_key.has_compact_attachment = false;
			} else {
				fog_key.variant = TILE_SHADER_FOG;
				if (fog_subpass_mode == TILE_FOG_SUBPASS_DUAL_SRC) {
					fog_key.has_compact_attachment = false;
				}
			}
			const auto fog_spec = tile_spec;
			const bool has_fog_pass_draw = active_deferred_fog &&
					((fog_key.view_features & (TILE_NATIVE_HEIGHT_FOG | TILE_AERIAL_PERSPECTIVE | TILE_FOG_DEBUG | TILE_CAMERA_WATER)) != 0u ||
							(!fog_spec.disable_fog && env_has_legacy_fog));
			if (active_deferred_fog) {
				tkey.view_features &= ~(TILE_NATIVE_HEIGHT_FOG | TILE_AERIAL_PERSPECTIVE | TILE_FOG_DEBUG | TILE_CAMERA_WATER | TILE_CAMERA_WATER_SUBMERGED);
				tile_spec.disable_fog = true;
			}
			uint32_t tile_variant = compact_export ? TILE_SHADER_COMPACT_NORMAL : 0u;
			if (tile_spec.area_lights != SceneShaderAngeUnified::SHADER_COUNT_NONE) {
				tile_variant |= TILE_SHADER_AREA_LIGHTS;
			}
			if ((tkey.view_features & (TILE_NATIVE_HEIGHT_FOG | TILE_AERIAL_PERSPECTIVE)) != 0u) {
				tile_variant |= TILE_SHADER_NATIVE_FOG;
			}
			if ((tkey.view_features & TILE_WORLD_REFLECTIONS) != 0u) {
				tile_variant |= TILE_SHADER_WORLD_REFLECTIONS;
			}
			if ((tkey.view_features & (TILE_HAS_FOLIAGE | TILE_HAS_CLEARCOAT | TILE_HAS_CHARACTER)) != 0u) {
				tile_variant |= TILE_SHADER_EXTENDED_SHADING;
			}
			if (is_multiview) {
				tile_variant |= TILE_SHADER_MULTIVIEW;
			}

			tile_lighting_constants.probe_count = probe_count;
			auto queue_tile = [&](TilePipelineKey p_key, const SceneShaderAngeUnified::ShaderSpecialization &p_spec) {
				p_key.spec_packed_0 = p_spec.packed_0;
				p_key.spec_packed_1 = p_spec.packed_1;
				p_key.spec_packed_2 = p_spec.packed_2;
#if defined(__ANDROID__)
				if (rr26.active && p_key.variant >= TILE_SHADER_DIR_FIRST && p_key.variant < TILE_SHADER_FOG) {
					rr26.variant = p_key.variant;
					rr26.features = p_key.view_features;
					rr26.layout = p_key.short_shadow_atlas;
					rr26.signature = TilePipelineKey::hash(p_key);
					rr26.spec0 = p_spec.packed_0;
					rr26.spec1 = p_spec.packed_1;
					if (p_key.short_shadow_atlas) {
						++rr26.queued;
						if (rr26.original) {
							p_key.short_shadow_atlas = false;
						}
					}
				}
#endif
				tile_draws.push_back(p_key);
			};

			const bool has_local_lights = tile_spec.omni_lights != SceneShaderAngeUnified::SHADER_COUNT_NONE ||
					tile_spec.spot_lights != SceneShaderAngeUnified::SHADER_COUNT_NONE ||
					tile_spec.area_lights != SceneShaderAngeUnified::SHADER_COUNT_NONE;
			// Works on BOTH B10G11R11F (32 bpp) and RGBA16F across iOS Metal & Android Vulkan (Adreno/Mali/PowerVR).
			// Split direct passes compute direct_ao inline, and tail Fog/AP/CameraWater runs after all lighting passes.
			const bool split_common = split_tile_eligible &&
					(active_deferred_fog || (!tile_fog_active && !tile_camera_water_active));
			const bool is_mali_coarse = (driver_quirks.tile_split_policy == AngeGpuDriverQuirks::TILE_SPLIT_MALI_COARSE);
			// ARM Mali Valhall stays on the same occupancy tier with GI active, so extra fullscreen
			// draws outweigh the smaller shader (+1.54 ms on Mali-G615 MC6). Mali keeps Base(Indirect+Dir+SharpRefl)
			// fused in 1 draw while still stripping Local/Area lights & Fog/AP/CameraWater out of the base shader.
			const bool split_sharp_refl = split_common && !is_mali_coarse &&
					(tile_variant & TILE_SHADER_WORLD_REFLECTIONS) != 0u &&
					(tkey.view_features & TILE_HAS_CLEARCOAT) == 0u;
			const bool split_local = split_common &&
					active_ubo_cpu.capsule_and_zbin_counts[3] > 0u && has_local_lights;
			const bool split_dir_and_indirect = split_common && !is_mali_coarse;
			if (split_common) {
				constexpr uint32_t local_features = TILE_OMNI_SHADOWS | TILE_SPOT_SHADOWS | TILE_PUNCTUAL_SHADOWS | TILE_AREA_TEXTURE;
				constexpr uint32_t dir_only_features = TILE_DIRECTIONAL_SHADOWS | TILE_DIRECTIONAL_LIGHT_SIZE | TILE_CONTACT_SHADOWS |
						TILE_SDSM_ACTIVE | TILE_DIR_SHADOW_MINMAX | TILE_WATER_RECEIVER | TILE_WATER_WAVE_FIELD | TILE_WATER_CAUSTIC_CHROMA;
				TilePipelineKey tkey_base = tkey;
				tkey_base.view_features &= ~local_features;
				tkey_base.preserve_alpha = true;
				SceneShaderAngeUnified::ShaderSpecialization base_spec = tile_spec;
				base_spec.omni_lights = base_spec.spot_lights = base_spec.area_lights = SceneShaderAngeUnified::SHADER_COUNT_NONE;
				base_spec.use_light_projector = false;
				base_spec.use_light_soft_shadows = false;
				base_spec.tile_area_shadows = false;

				if (split_dir_and_indirect) {
					const uint32_t extended = (tile_variant & TILE_SHADER_EXTENDED_SHADING) ? 1u : 0u;
					const uint32_t ind_base = compact_export ? TILE_SHADER_INDIRECT_MRT_FIRST : TILE_SHADER_INDIRECT_FIRST;
					uint32_t refl_slot = 0u;
					if (split_sharp_refl) {
						refl_slot = 2u;
					} else if ((tile_variant & TILE_SHADER_WORLD_REFLECTIONS) != 0u) {
						refl_slot = 4u;
					}
					TilePipelineKey ind_key = tkey_base;
					ind_key.variant = ind_base + extended + refl_slot;
					ind_key.view_features &= ~(dir_only_features | TILE_CHECK_RECEIVER_MASK);
					SceneShaderAngeUnified::ShaderSpecialization ind_spec = base_spec;
					ind_spec.directional_lights = SceneShaderAngeUnified::SHADER_COUNT_NONE;
					ind_spec.use_directional_soft_shadows = false;
					ind_spec.directional_soft_shadow_samples = 0;
					ind_spec.directional_penumbra_shadow_samples = 0;
					queue_tile(ind_key, ind_spec);

					if (p_render_data->directional_light_count > 0) {
						const uint32_t dir_base = compact_export ? TILE_SHADER_DIR_MRT_FIRST : TILE_SHADER_DIR_FIRST;
						TilePipelineKey dir_key = tkey_base;
						dir_key.variant = dir_base + extended;
						dir_key.view_features &= dir_only_features | TILE_HAS_FOLIAGE | TILE_HAS_CLEARCOAT | TILE_HAS_CHARACTER |
								TILE_CHECK_RECEIVER_MASK | TILE_SCREEN_GI | TILE_CAPSULE_AO | TILE_NO_DEBUG_DISABLED |
								TILE_WORKING_ACESCG | TILE_EARLY_STENCIL | TILE_ORTHO_CAMERA;
						SceneShaderAngeUnified::ShaderSpecialization dir_spec = {};
						dir_spec.directional_lights = base_spec.directional_lights;
						dir_spec.use_directional_soft_shadows = base_spec.use_directional_soft_shadows;
						dir_spec.directional_soft_shadow_samples = base_spec.directional_soft_shadow_samples;
						dir_spec.directional_penumbra_shadow_samples = base_spec.directional_penumbra_shadow_samples;
						dir_spec.luminance_multiplier = base_spec.luminance_multiplier;
						// The split pass historically leaves at_most_two_shadow_cascades clear.
						// That bit also changes PCF sampling, so specialize only the atlas layout.
						if ((dir_key.view_features & TILE_DIRECTIONAL_SHADOWS) && base_spec.at_most_two_shadow_cascades) {
							dir_key.short_shadow_atlas = true;
						}
						queue_tile(dir_key, dir_spec);
					}
				} else {
					// ARM Mali coarse path: 1 draw for Indirect + Dir (+ SharpRefl), with Local & Fog stripped.
					tkey_base.variant = _tile_base_variant(tile_variant);
					queue_tile(tkey_base, base_spec);
				}

				if (split_sharp_refl) {
					// Add glossy world reflection lobe (pre-fog when tail fog pass is active).
					TilePipelineKey tkey_sharp = tkey;
					tkey_sharp.variant = _tile_sharp_variant(tile_variant, compact_export);
					tkey_sharp.preserve_alpha = true;
					tkey_sharp.view_features &= TILE_WORLD_REFLECTIONS | TILE_HAS_FOLIAGE | TILE_HAS_CHARACTER |
							TILE_WORLD_GI | TILE_VOXEL_LOBE_C0 | TILE_SCREEN_GI | TILE_CAPSULE_AO | TILE_NO_DEBUG_DISABLED |
							TILE_SKY_CAPTURE_BLEND | TILE_NATIVE_HEIGHT_FOG | TILE_AERIAL_PERSPECTIVE | TILE_ORTHO_CAMERA | TILE_FOG_DEBUG | TILE_WORKING_ACESCG | TILE_EARLY_STENCIL;
					SceneShaderAngeUnified::ShaderSpecialization sharp_spec = {};
					sharp_spec.reflection_probes = tile_spec.reflection_probes;
					sharp_spec.scene_use_reflection_cubemap = tile_spec.scene_use_reflection_cubemap;
					sharp_spec.disable_fog = tile_spec.disable_fog;
					sharp_spec.use_depth_fog = tile_spec.use_depth_fog;
					sharp_spec.use_fog_height_density = tile_spec.use_fog_height_density;
					sharp_spec.luminance_multiplier = tile_spec.luminance_multiplier;
					queue_tile(tkey_sharp, sharp_spec);
				}

				if (split_local) {
					// Scissored Z-bin local lights (Omni/Spot/Area LTC) with inline direct_ao.
					TilePipelineKey tkey_local = tkey;
					tkey_local.variant = _tile_local_variant(tile_variant, compact_export);
					tkey_local.view_features &= local_features | TILE_HAS_FOLIAGE | TILE_HAS_CLEARCOAT | TILE_HAS_CHARACTER |
							TILE_CHECK_RECEIVER_MASK | TILE_SCREEN_GI | TILE_CAPSULE_AO | TILE_NO_DEBUG_DISABLED |
							TILE_WORKING_ACESCG | TILE_EARLY_STENCIL | TILE_ORTHO_CAMERA;
					SceneShaderAngeUnified::ShaderSpecialization local_spec = {};
					local_spec.omni_lights = tile_spec.omni_lights;
					local_spec.spot_lights = tile_spec.spot_lights;
					local_spec.area_lights = tile_spec.area_lights;
					local_spec.use_light_projector = tile_spec.use_light_projector;
					local_spec.projector_use_mipmaps = tile_spec.projector_use_mipmaps;
					local_spec.use_light_soft_shadows = tile_spec.use_light_soft_shadows;
					local_spec.tile_area_shadows = tile_spec.tile_area_shadows;
					local_spec.soft_shadow_samples = tile_spec.soft_shadow_samples;
					local_spec.penumbra_shadow_samples = tile_spec.penumbra_shadow_samples;
					local_spec.luminance_multiplier = tile_spec.luminance_multiplier;
					queue_tile(tkey_local, local_spec);
				}
			} else {
				tkey.variant = tile_variant;
				queue_tile(tkey, tile_spec);
			}
			if (fog_subpass_mode == TILE_FOG_SUBPASS_NONE && has_fog_pass_draw) {
				queue_tile(fog_key, fog_spec);
			}
		}
		if (fog_subpass_mode != TILE_FOG_SUBPASS_NONE) {
			if (render_list[RENDER_LIST_OPAQUE].elements.size() > 0) {
				// Reconstruct tail fog/water draw in dedicated Subpass 1b (Metal FBFetch / Vulkan Dual-Src+MRT / Vulkan lit_color).
				const uint32_t fog_subpass_idx = mp_tile_subpass + 1u;
				const bool fog_uses_compose = (fog_subpass_mode == TILE_FOG_SUBPASS_METAL_FBFETCH || fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT);
				TilePipelineKey fog_key;
				fog_key.fb_format = main_fb_fmt;
				fog_key.subpass = fog_subpass_idx;
				fog_key.has_compact_attachment = false;
				fog_key.variant = fog_uses_compose
						? (tile_camera_water_active ? TILE_SHADER_FOG_WATER_COMPOSE : TILE_SHADER_FOG_COMPOSE)
						: TILE_SHADER_FOG;
				SceneShaderAngeUnified::ShaderSpecialization fog_spec = base_specialization;
				const auto *scene = p_render_data->scene_data;
				const bool ortho = scene->cam_projection.is_orthogonal();
				if (ortho) {
					fog_key.view_features |= TILE_ORTHO_CAMERA;
				}
				const bool native_height_fog = fog.options[2] > 0.0f;
				const Vector4 &ap = scene->aerial_perspective_parameters;
				const bool aerial = ap.x > 0.0f || ap.y > 0.0f;
				const bool air_debug = ap.z > 0.0f || fog.options[1] > 0.0f;
				if (air_debug) {
					fog_key.view_features |= TILE_FOG_DEBUG;
				}
				if (native_height_fog) {
					fog_spec.disable_fog = true;
				}
				constexpr float ap_start = 100.0f;
				const float fog_start = native_height_fog ? fog.density[3] : 0.0f;
				const float limit = aerial ? MAX(fog_start, ap_start) : fog_start;
				const real_t max_opaque_dist = !air_debug && !ortho && !is_multiview ? _max_opaque_distance(scene->cam_transform.origin, limit) : Math::INF;
				const bool before_fog = fog_start > 0.0f && max_opaque_dist <= fog_start;
				if ((native_height_fog && !before_fog) || (!is_reflection_probe && NearVolumetricFog::mode(rb.ptr()) != 0)) {
					fog_key.view_features |= TILE_NATIVE_HEIGHT_FOG;
				}
				const bool legacy_fog = aerial && !fog_spec.disable_fog && env_has_legacy_fog;
				if (aerial && (max_opaque_dist > ap_start || legacy_fog)) {
					fog_key.view_features |= TILE_AERIAL_PERSPECTIVE;
				}
				if (coverage_resolve) {
					fog_key.view_features |= TILE_EARLY_STENCIL;
				}
				if (bool(post_state.get("working_acescg", false))) {
					fog_key.view_features |= TILE_WORKING_ACESCG;
				}
				if (tile_camera_water_active) {
					fog_key.view_features |= TILE_CAMERA_WATER;
					if (active_ubo_cpu.water_reflection_params[2] > 0.5f) {
						fog_key.view_features |= TILE_WATER_SHAFTS_PRECOMPUTED;
					}
					if (strictly_submerged && active_ubo_cpu.water_profile.control[0] < 0.5f) {
						fog_key.view_features |= TILE_CAMERA_WATER_SUBMERGED;
					}
				}
				const bool need_subpass_draw = (fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT) ||
						(fog_key.view_features & (TILE_NATIVE_HEIGHT_FOG | TILE_AERIAL_PERSPECTIVE | TILE_FOG_DEBUG | TILE_CAMERA_WATER)) != 0u ||
						(!fog_spec.disable_fog && env_has_legacy_fog);
				if (need_subpass_draw) {
					fog_key.spec_packed_0 = fog_spec.packed_0;
					fog_key.spec_packed_1 = fog_spec.packed_1;
					fog_key.spec_packed_2 = fog_spec.packed_2;
					tile_draws.push_back(fog_key);
				}
			}
		}
		for (const TilePipelineKey &key : tile_draws) {
			_request_tile_lighting_pipeline(key, true);
		}
		if (use_flora_tile_vis && rb->get_flora_prepare_callback().is_valid()) {
			// Coverage resolves before lighting. Otherwise visibility follows the last lighting pass.
			const uint32_t vis_pass = coverage_resolve ? 1u : mp_tile_subpass + 1u + uint32_t(fog_subpass_mode != TILE_FOG_SUBPASS_NONE);
			rb->get_flora_prepare_callback().call(int64_t(main_fb_fmt), int64_t(vis_pass), flora_desktop_compute, flora_has_velocity, coverage_resolve);
		}
		RENDER_TIMESTAMP("Main Multipass (GBuf+Flora+Tile+Sky)");
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(main_fb, clear_flags, clears, 0.0f, 0, p_render_data->render_region, RDD::BreadcrumbMarker::OPAQUE_PASS);

		if (!hw_depth_input && copy_canvas && !is_multiview) {
			RID canvas_tex = texture_storage->render_target_get_rd_texture(rb->get_render_target());
			bool hdr_rt = texture_storage->render_target_is_using_hdr(rb->get_render_target());
			copy_effects->copy_to_drawlist(draw_list, main_fb_fmt, canvas_tex, !hdr_rt, rb->get_luminance_multiplier());
		}

		// Subpass 0: Render Opaque & Cutout G-Buffer
		if (render_list[RENDER_LIST_OPAQUE].elements.size() > 0) {
			gbuffer_params.render_pass_uniform_set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_OPAQUE, false);
			_render_list(draw_list, main_fb_fmt, &gbuffer_params, 0, gbuffer_params.element_count);
		}

		auto draw_flora = [&](const Callable &resolve_callback) {
			// Flora on-chip visibility buffer + Stencil 0x80
			RD::get_singleton()->draw_command_begin_label("Flora Subpass Vis");
			draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
			rb->get_flora_subpass_vis_callback().call(int64_t(draw_list), int64_t(main_fb_fmt), int64_t(RD::get_singleton()->draw_list_get_current_pass()), p_render_data);
			RD::get_singleton()->draw_command_end_label();

			// Single-sample on-chip Flora resolve (subpassLoad + Early-Stencil == 0x80)
			RD::get_singleton()->draw_command_begin_label("Flora Subpass Resolve");
			draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
			resolve_callback.call(int64_t(draw_list), int64_t(main_fb_fmt), int64_t(RD::get_singleton()->draw_list_get_current_pass()), p_render_data, false, flora_has_velocity);
			RD::get_singleton()->draw_command_end_label();
			velocity_cleared_by_flora_subpass = flora_has_velocity;
		};
		if (coverage_resolve) {
			draw_flora(rb->get_flora_coverage_resolve_callback());
		}

		// On-chip deferred lighting. Both split draws use this same subpass, including after Flora.
		draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
		auto draw_tiles = [&]() {
			const uint32_t subpass = RD::get_singleton()->draw_list_get_current_pass();
			const RID fog_scene_color_in = (fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT)
					? rb_data->lit_color
					: (tile_output ? rb_data->tile_color : rb->get_internal_texture());
			for (const TilePipelineKey &p_key : tile_draws) {
				if (p_key.subpass != subpass) {
					continue;
				}
				const TilePipelineJob *job = tile_lighting_pipelines.getptr(p_key);
				ERR_CONTINUE(!job);
				const RID shader = job->shader;
				const RID pipeline = tile_pipeline_tasks.get_pipeline(*job, job->id, true, RSE::PIPELINE_SOURCE_SPECIALIZATION);
				ERR_CONTINUE(pipeline.is_null());
				const RID base_set = _get_tile_base_uniform_set(p_key.variant, shader);
				const bool is_fog_compose_draw = (p_key.variant == TILE_SHADER_FOG_COMPOSE || p_key.variant == TILE_SHADER_FOG_WATER_COMPOSE);
				const bool uses_dir_shadow = ((p_key.variant < TILE_SHADER_LOCAL_FIRST || (p_key.variant >= TILE_SHADER_DIR_FIRST && p_key.variant < TILE_SHADER_FOG)) && p_render_data->directional_light_count > 0);
				const RID rp_set = resolve_main_rp_uset(shader, RENDER_LIST_OPAQUE, uses_dir_shadow);
				uint32_t gbuf_slot = 0u;
				if (p_key.variant == TILE_SHADER_FOG) {
					gbuf_slot = 4u;
				} else if (p_key.variant >= TILE_SHADER_DIR_FIRST) {
					gbuf_slot = 3u;
				} else if (p_key.variant >= TILE_SHADER_INDIRECT_FIRST) {
					gbuf_slot = 0u;
				} else if (p_key.variant >= TILE_SHADER_SHARP_FIRST) {
					gbuf_slot = 2u;
				} else if (p_key.variant >= TILE_SHADER_LOCAL_FIRST) {
					gbuf_slot = 1u;
				}
				const RID gbuf_set = is_fog_compose_draw
						? rb_data->get_fog_compose_input_uniform_set(shader, fog_scene_color_in)
						: rb_data->get_gbuffer_input_uniform_set(shader, gbuf_slot);

				RD *rd = RD::get_singleton();
				rd->draw_list_bind_render_pipeline(draw_list, pipeline);
				rd->draw_list_bind_uniform_set(draw_list, base_set, 0);
				rd->draw_list_bind_uniform_set(draw_list, rp_set, 1);
				rd->draw_list_bind_uniform_set(draw_list, gbuf_set, 2);
				rd->draw_list_set_push_constant(draw_list, &tile_lighting_constants, sizeof(tile_lighting_constants));
				const bool scissor = p_key.variant >= TILE_SHADER_LOCAL_FIRST && p_key.variant < TILE_SHADER_SHARP_FIRST && zbin_light_grid.get_light_pixel_rect().has_area();
				if (scissor) {
					rd->draw_list_enable_scissor(draw_list, zbin_light_grid.get_light_pixel_rect());
				}
				rd->draw_list_draw(draw_list, false, 1u, 3u);
#if defined(__ANDROID__)
				if (rr26.active && rr26.queued && rr26.variant == p_key.variant && p_key.short_shadow_atlas != rr26.original) {
					++rr26.issued;
				}
#endif
				if (scissor) {
					rd->draw_list_disable_scissor(draw_list);
				}
			}
		};
		DEV_ASSERT(RD::get_singleton()->draw_list_get_current_pass() == mp_tile_subpass);
		draw_tiles();
		if (fog_subpass_mode != TILE_FOG_SUBPASS_NONE) {
			draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
			draw_tiles();
		}

		// Submit successors only after the visible passes have consumed their
		// PSOs. Even low-priority jobs can contend for the same driver locks.
		for (TilePipelineKey stable : tile_draws) {
			if (stable.view_features & TILE_SKY_CAPTURE_BLEND) {
				// The capture transition ends without another change to the pipeline layout.
				// Prepare that successor at low priority. Never use it for a blended draw.
				stable.view_features &= ~TILE_SKY_CAPTURE_BLEND;
				_request_tile_lighting_pipeline(stable, false);
			}
		}

		if (use_flora_tile_vis && flora_desktop_compute) {
			// Subpass 2: Flora VisBuffer + Stencil 0x80, then close RenderPass for Desktop 8x8 Tile Compute Resolve:
			RD::get_singleton()->draw_command_begin_label("Flora Subpass Vis");
			draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
			rb->get_flora_subpass_vis_callback().call(int64_t(draw_list), int64_t(main_fb_fmt), int64_t(RD::get_singleton()->draw_list_get_current_pass()), p_render_data);
			RD::get_singleton()->draw_command_end_label();
			RD::get_singleton()->draw_list_end();
#if defined(__ANDROID__)
			rr26.finish();
#endif
			if (profile) {
				RD::get_singleton()->capture_timestamp(String(pass_profile) + "/end");
			}

			if (flora_has_velocity) {
				RID mv_fb = rb_data->get_motion_vectors_fb(false);
				if (mv_fb.is_valid()) {
					Vector<Color> mv_clear = { Color(-1.0f, -1.0f, 0.0f, 0.0f) };
					RD::get_singleton()->draw_list_begin(mv_fb, RD::DRAW_CLEAR_COLOR_0, mv_clear);
					RD::get_singleton()->draw_list_end();
					velocity_cleared_by_flora_subpass = true;
				}
			}

			RD::get_singleton()->draw_command_begin_label("Flora Tile Compute Resolve");
			resolve_flora_tiles(rb, p_render_data, false, flora_has_velocity);
			RD::get_singleton()->draw_command_end_label();

			if ((!defer_fog && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) || draw_sky || draw_sky_fog_only || (!separate_transparents && has_alpha)) {
				RID post_fb = rb_data->get_single_forward_fb(false);
				RD::FramebufferFormatID post_fmt = RD::get_singleton()->framebuffer_get_format(post_fb);
				if ((draw_sky || draw_sky_fog_only)) {
					sky.prepare_background_pipeline(p_render_data->environment, post_fmt, 0u);
				}
				if (spatial_view) {
					if (!defer_fog) {
						spatial_view->forward = { post_fmt };
					}
					if (!separate_transparents) {
						spatial_view->alpha = { post_fmt };
					}
				}
				if (!is_reflection_probe && p_render_data->scene_data->view_count == 1 && rb.is_valid() && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
					if (!defer_fog) {
						last_external_opaque_fb_format = post_fmt;
						last_external_opaque_subpass = 0u;
						last_external_opaque_defer_fog = false;
					}
					if (!separate_transparents) {
						last_external_transparent_fb_format = post_fmt;
						last_external_transparent_subpass = 0u;
					}
				}
				if (prepare_external_color) {
					if (!defer_fog && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
						prepare_external_list(RENDER_LIST_CUSTOM_FORWARD, PASS_MODE_COLOR, post_fmt, 0u, false, false);
					}
					if (!separate_transparents && has_alpha) {
						prepare_external_list(RENDER_LIST_ALPHA, PASS_MODE_COLOR_TRANSPARENT, post_fmt, 0u, false, false, water_count);
					}
				}
				const bool time_post_water = measure_water && !inline_water_timing && !separate_transparents;
				if (time_post_water) {
					water_timestamp(SNAME("> Water containing pass"));
				}
				RD::DrawListID pdl = RD::get_singleton()->draw_list_begin(post_fb, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 1.0f, 0, p_render_data->render_region);
				if (!defer_fog && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
					RID rp_cf_set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_CUSTOM_FORWARD, true);
					RenderListParameters params(render_list[RENDER_LIST_CUSTOM_FORWARD].elements.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].element_info.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].elements.size(), reverse_cull, PASS_MODE_COLOR, rp_cf_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, true);
					params.allow_reflection_probes = quality.local_reflections;
					params.forward_features = base_forward_features;
					params.framebuffer_format = post_fmt;
					params.subpass = 0;
					if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, false, post_fmt, 0u, params.native_pass)) {
						params.external_prepared_render_data = p_render_data;
					}
					_render_list(pdl, post_fmt, &params, 0, params.element_count);
				}
				if (draw_sky || draw_sky_fog_only) {
					sky.draw_sky(pdl, rb, p_render_data->environment, post_fb, time, inverse_luminance_multiplier, sky_brightness_multiplier, draw_sky_fog_only ? &flat_background : nullptr);
				}
				if (!separate_transparents) {
					draw_transparents(pdl, post_fmt, 0);
				}
				RD::get_singleton()->draw_list_end();
				if (time_post_water) {
					water_timestamp(SNAME("< Water containing pass"));
				}
			} else if (!separate_transparents) {
				draw_transparents(0, 0, 0);
			}
			if (!separate_transparents) {
				dispatch_late_particle_collision_phase(RD::get_singleton(), p_render_data, is_reflection_probe, false);
			}
		} else {
			if (use_flora_tile_vis && !coverage_resolve) {
				draw_flora(rb->get_flora_subpass_resolve_callback());
			}

			// Final Subpass (2, or 4 with FloraTileVis): Sky + Custom-Light Forward Escape Hatch + Merged Transparents
			draw_list = RD::get_singleton()->draw_list_switch_to_next_pass();
			const uint32_t forward_subpass = RD::get_singleton()->draw_list_get_current_pass();
			if (fused_water_layout && water_pyramid) {
				fused_format = main_fb_fmt;
				fused_subpass = forward_subpass;
			}

			if (!defer_fog && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
				RID rp_cf_set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_CUSTOM_FORWARD, true);
				RenderListParameters params(render_list[RENDER_LIST_CUSTOM_FORWARD].elements.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].element_info.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].elements.size(), reverse_cull, PASS_MODE_COLOR, rp_cf_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, true);
				params.allow_reflection_probes = quality.local_reflections;
				params.forward_features = base_forward_features;
				params.framebuffer_format = main_fb_fmt;
				params.subpass = forward_subpass;
				if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, false, main_fb_fmt, forward_subpass, params.native_pass)) {
					params.external_prepared_render_data = p_render_data;
				}
				_render_list(draw_list, main_fb_fmt, &params, 0, params.element_count);
			}

			if (draw_sky || draw_sky_fog_only) {
				sky.draw_sky(draw_list, rb, p_render_data->environment, main_fb, time, inverse_luminance_multiplier, sky_brightness_multiplier, draw_sky_fog_only ? &flat_background : nullptr);
			}

			if (!separate_transparents) {
				draw_transparents(draw_list, main_fb_fmt, forward_subpass);
			}
			if (tile_output) {
				_post_process_subpass(rb_data->tile_color, main_fb, p_render_data);
			}
			RD::get_singleton()->draw_list_end();
			if (!separate_transparents) {
				dispatch_late_particle_collision_phase(RD::get_singleton(), p_render_data, is_reflection_probe, false);
			}
#if defined(__ANDROID__)
			rr26.finish();
#endif
			if (profile) {
				RD::get_singleton()->capture_timestamp(String(pass_profile) + "/end");
			}
			if (measure_water && !inline_water_timing && water_input) {
				water_timestamp(SNAME("< Water containing pass"));
			}
		}
		if (preserve_main_depth) {
			// History samples depth only. RDG still promotes stencil for later attachment loads.
			RD::get_singleton()->texture_preserve_depth(depth_ping);
		} else if (discard_gbuf_depth) {
			RD::get_singleton()->texture_set_discardable(depth_ping, false);
		}
	}

	// In the fused pass all G-buffer and Flora pixels are eligible. Only forward
	// materials need to override the mask. Keep the mask out of the tile G-buffer.
	if (defer_fog && !use_msaa) {
		RID mask = rb->get_texture(SNAME("mobile_fog"), SNAME("mask"));
		if (render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
			RID mask_fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(rb->get_view_count(), mask);
			RD::get_singleton()->draw_list_begin(mask_fb, RD::DRAW_CLEAR_COLOR_0, { Color(1.0f, 0.0f, 0.0f, 1.0f) });
			RD::get_singleton()->draw_list_end();
		} else {
			RID fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(rb->get_view_count(), rb->get_internal_texture(), rb->get_depth_texture(), mask);
			RD::FramebufferFormatID fmt = RD::get_singleton()->framebuffer_get_format(fb);
			if (spatial_view) {
				spatial_view->forward = { fmt };
			}
			if (!is_reflection_probe && p_render_data->scene_data->view_count == 1 && rb.is_valid() && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
				last_external_opaque_fb_format = fmt;
				last_external_opaque_subpass = 0u;
				last_external_opaque_defer_fog = true;
			}
			if (prepare_external_color) {
				prepare_external_list(RENDER_LIST_CUSTOM_FORWARD, PASS_MODE_COLOR, fmt, 0u, true, false);
			}
			RD::DrawListID dl = RD::get_singleton()->draw_list_begin(fb, RD::DRAW_CLEAR_COLOR_1 | stencil_flags, Vector<Color>({ Color(), Color(1.0f, 0.0f, 0.0f, 1.0f) }), 0, 0, p_render_data->render_region);
			RID set = resolve_main_rp_uset(scene_shader.default_shader_rd, RENDER_LIST_CUSTOM_FORWARD, true);
			RenderListParameters params(render_list[RENDER_LIST_CUSTOM_FORWARD].elements.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].element_info.ptr(), render_list[RENDER_LIST_CUSTOM_FORWARD].elements.size(), reverse_cull, PASS_MODE_COLOR, set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, true);
			params.defer_opaque_fog = true;
			params.allow_reflection_probes = quality.local_reflections;
			params.forward_features = base_forward_features;
			params.framebuffer_format = fmt;
			if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, true, fmt, 0u, params.native_pass)) {
				params.external_prepared_render_data = p_render_data;
			}
			_render_list(dl, fmt, &params, 0, params.element_count);
			RD::get_singleton()->draw_list_end();
		}
	}

	// MSAA uses forward rendering. Rasterize its opaque surfaces into the same
	// single-sample export; only transient depth is needed for visibility.
	// For tile rendering, supplement the tile output with custom-forward draws.
	if (compact_export && (use_msaa || !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty())) {
		RID depth;
		if (use_msaa) {
			if (!rb->has_texture(SNAME("compact_geometry"), SNAME("depth"))) {
				rb->create_texture(SNAME("compact_geometry"), SNAME("depth"), RD::DATA_FORMAT_D32_SFLOAT,
						RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_TRANSIENT_BIT, RD::TEXTURE_SAMPLES_1, Size2i(), 0, 1, false, true);
			}
			depth = rb->get_texture(SNAME("compact_geometry"), SNAME("depth"));
		} else {
			depth = rb->get_depth_texture();
		}
		auto *rd = RD::get_singleton();
		RID fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(rb->get_view_count(), rb_data->compact_normal, depth);
		auto list = rd->draw_list_begin(fb, use_msaa ? uint32_t(RD::DRAW_CLEAR_ALL) : stencil_flags, use_msaa ? Vector<Color>({ Color(0, 0, 0, 0) }) : Vector<Color>(), 0.f, 0, p_render_data->render_region);
		auto fmt = rd->framebuffer_get_format(fb);
		for (auto list_type : { RENDER_LIST_OPAQUE, RENDER_LIST_CUSTOM_FORWARD }) {
			auto &items = render_list[list_type];
			if (items.elements.is_empty() || (!use_msaa && list_type == RENDER_LIST_OPAQUE)) {
				continue;
			}
			RID uniforms = resolve_main_rp_uset(scene_shader.default_shader_rd, list_type, true);
			RenderListParameters params(items.elements.ptr(), items.element_info.ptr(), items.elements.size(), reverse_cull, PASS_MODE_COMPACT, uniforms, base_specialization, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, rb->get_view_count(), 0, true);
			params.framebuffer_format = fmt;
			_render_list(list, fmt, &params, 0, params.element_count);
		}
		rd->draw_list_end();
	}
	bool depth_copied_this_frame = false;
	// End of opaque rendering. Sample the completed hardware depth, including
	// Flora, without exposing any memoryless G-buffer attachment.
	if (screen_air) {
		RID depth = rb->get_depth_texture(0);
		RID target;
		if (use_msaa) {
			_render_buffers_ensure_depth_texture(p_render_data);
			aerial_perspective.record_scene_depth_copy(!resolve_depth);
			_render_buffers_copy_depth_texture(p_render_data, !resolve_depth, true);
			depth_copied_this_frame = true;
			depth = rb->get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH, 0, 0);
			// Blend into the samples too, so transparent resolve retains the clouds.
			target = rb_data->get_single_forward_fb(resolve_depth);
		} else {
			target = FramebufferCacheRD::get_singleton()->get_cache(rb->get_internal_texture());
		}
		HalfResAirJob jobs[3];
		const float cloud_gain = inverse_luminance_multiplier * sky_brightness_multiplier;
		if (screen_clouds) {
			jobs[0] = screen_cloud.prepare(p_render_data, rb_data->cloud_history, depth, target, cloud_gain, frame);
		}
		if (shafts || local_volumes) {
			const RID attributes = p_render_data->camera_attributes;
			const float exposure = attributes.is_valid() ? RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(attributes) : 1.f;
			const float gain = inverse_luminance_multiplier * exposure;
			if (shafts) {
				jobs[1] = world_shafts.prepare(p_render_data, rb_data->shaft_history, depth, target, gain, frame);
			}
			const Rect2i fog_rect = zbin_light_grid.get_fog_pixel_rect();
			if (local_volumes && fog_rect.has_area()) {
				jobs[2] = local_fog.prepare(p_render_data, rb_data->local_history, depth, target, gain,
						frame, zbin_light_grid, fog_terrain_texture(rb.ptr()), active_ubo_cpu, fog_rect);
			}
		}
		const HalfResAirComposite &cloud_comp = jobs[0].composite;
		const HalfResAirComposite &shaft_comp = jobs[1].composite;
		const HalfResAirComposite &fog_comp = jobs[2].composite;
		// Fuse Clouds + Lightning + Shafts + LocalFog composites into ONE TBDR render pass
		// so the full-resolution RGBA16F scene buffer stays on-chip in GMEM across all blends.
		if (jobs[0].valid() || jobs[1].valid() || jobs[2].valid()) {
			dispatch_air_jobs(jobs);
			RENDER_TIMESTAMP("Unified Air FusedComposite");
			RD *rd = RD::get_singleton();
			RD::DrawListID draw = rd->draw_list_begin(target, RD::DRAW_DEFAULT_ALL, {}, 1.f, 0, p_render_data->render_region);
			if (cloud_comp.valid()) {
				rd->draw_list_bind_render_pipeline(draw, cloud_comp.pipeline);
				rd->draw_list_bind_uniform_set(draw, cloud_comp.uniform_set, 0);
				rd->draw_list_draw(draw, false, 1, 3);
				screen_cloud.draw_bolt_into(draw, p_render_data, depth, target, cloud_gain, frame);
			}
			if (shaft_comp.valid()) {
				rd->draw_list_bind_render_pipeline(draw, shaft_comp.pipeline);
				rd->draw_list_bind_uniform_set(draw, shaft_comp.uniform_set, 0);
				rd->draw_list_draw(draw, false, 1, 3);
			}
			if (fog_comp.valid()) {
				if (fog_comp.scissor.has_area() && p_render_data->render_region == Rect2i()) {
					rd->draw_list_enable_scissor(draw, fog_comp.scissor);
				}
				rd->draw_list_bind_render_pipeline(draw, fog_comp.pipeline);
				rd->draw_list_bind_uniform_set(draw, fog_comp.uniform_set, 0);
				rd->draw_list_draw(draw, false, 1, 3);
			}
			rd->draw_list_end();
		}
	}

	// At this point opaque color (including its MSAA resolve) is available to effects and refractive materials.
	RENDER_TIMESTAMP("Unified PreTransparent & Copies");
	// Post-Translucency Distortion: materials with render_priority >= 100 reading SCREEN_TEXTURE
	// defer the screen copy until after render_priority < 100 translucent draws (including flushed
	// half-res particle runs), so shockwaves/lenses/heat-haze refract glowing translucent VFX behind them.
	constexpr uint8_t kPostAlphaScreenCopyPriority = uint8_t(100 - RSE::MATERIAL_RENDER_PRIORITY_MIN);
	auto ensure_screen_texture_mobile = [&]() {
#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
		if (rb->has_internal_texture() && !rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR)) {
			const Size2i internal_size = rb->get_internal_size();
			const Size2i back_size(MAX(1, internal_size.x / 2), MAX(1, internal_size.y / 2));
			const uint32_t usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
			rb->create_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR, rb->get_base_data_format(), usage_bits, RD::TEXTURE_SAMPLES_1, back_size, 0U, 1U);
		}
#else
		_render_buffers_ensure_screen_texture(p_render_data);
#endif
	};
	auto copy_screen_texture_mobile = [&](const Span<char> p_label) {
#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
		if (rb->has_internal_texture()) {
			const Size2i dest_size = rb->get_texture_slice_size(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR, 0);
			if (dest_size.x > 0 && dest_size.y > 0) {
				RD::get_singleton()->draw_command_begin_label(p_label);
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					RID src_texture = rb->get_internal_texture(v);
					RID dest = rb->get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR, v, 0);
					RID dest_fb = FramebufferCacheRD::get_singleton()->get_cache(dest);
					if (src_texture.is_valid() && dest_fb.is_valid()) {
						copy_effects->copy_to_fb_rect(src_texture, dest_fb, Rect2i(0, 0, dest_size.x, dest_size.y));
					}
				}
				RD::get_singleton()->draw_command_end_label();
			}
		}
#else
		RD::get_singleton()->draw_command_begin_label(p_label);
		_render_buffers_copy_screen_texture(p_render_data);
		RD::get_singleton()->draw_command_end_label();
#endif
	};
	bool screen_texture_copied_pre_transparent = false;
	if (separate_transparents) {
		if (ce_has_pre_transparent || scene_state.used_screen_texture) {
			RENDER_TIMESTAMP("Pre-Transparent Copies & Effects");
		}
		if (ce_has_pre_transparent) {
			_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT, p_render_data);
			if (defer_fog) {
				mobile_fog.finish(rb);
			}
		}
		if (scene_state.used_screen_texture) {
			ensure_screen_texture_mobile();
		}
	}
	// Both destinations are single-view, full-size R32F color attachments.
	const bool copy_depth_pair = copy_depth && copy_water_depth && !use_msaa;
	// DoF and MSAA screen GI share the R32F opaque depth copy with depth-reading materials.
	if (copy_depth) {
		_render_buffers_ensure_depth_texture(p_render_data);
		if (copy_depth && !(screen_air && use_msaa && !ce_has_pre_transparent)) {
			const bool resolve_msaa_depth = use_msaa && (!resolve_depth || (msaa_gi && ce_has_pre_transparent));
			aerial_perspective.record_scene_depth_copy(resolve_msaa_depth);
			if (copy_depth_pair) {
				const RID back = rb->get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH, 0, 0);
				const RID saved = water_depth_snapshot;
				copy_effects->copy_depth_pair(rb->get_depth_texture(0), rb->get_depth_texture(), FramebufferCacheRD::get_singleton()->get_cache(back, saved));
			} else {
				_render_buffers_copy_depth_texture(p_render_data, resolve_msaa_depth, msaa_gi || msaa_dof || using_engine_taau);
			}
			depth_copied_this_frame = true;
		}
	}
	if (copy_water_depth && !copy_depth_pair) {
		copy_effects->copy_to_fb_rect(rb->get_depth_texture(), FramebufferCacheRD::get_singleton()->get_cache(water_depth_snapshot),
				Rect2i(Point2i(), screen_size), false, false, false, false, RID(), false, false, false, false, Rect2(), 1.f, false);
	}
	if (separate_transparents) {
		dispatch_late_particle_collision_phase(RD::get_singleton(), p_render_data, is_reflection_probe, depth_copied_this_frame);
		_append_late_generated_alpha_surfaces(p_render_data, generated_surfaces);
		has_alpha = !render_list[RENDER_LIST_ALPHA].elements.is_empty();
		has_after_dof_alpha = !is_reflection_probe && !render_list[RENDER_LIST_ALPHA_AFTER_DOF].elements.is_empty();
	}
	if (water_pyramid) {
		auto *rd = RD::get_singleton();
		rd->draw_command_begin_label("Water opaque pyramid");
		water_timestamp(SNAME("> Water opaque pyramid"));
		RENDER_TIMESTAMP("Water Scene & Depth Copy");
		// Snapshot the opaque scene in native attachment units, before any transparent draw.
		water_scene_color_full = rb->create_texture(SNAME("ange_water_refraction"), SNAME("scene_color_full"),
				rb->get_base_data_format(), RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT);
		rd->texture_copy(rb->get_internal_texture(), water_scene_color_full, Vector3(), Vector3(),
				Vector3(screen_size.x, screen_size.y, 1), 0, 0, 0, 0);
		const RID saved_depth = water_depth_snapshot;
		RENDER_TIMESTAMP("Water HiZ Pyramid");
		hybrid_gi.produce_water_pyramid(rb, rb_data->screen_history, quality, p_render_data->scene_data->get_cam_projection(),
				p_render_data->scene_data->cam_transform, saved_depth, frame, full_water_hiz, current_screen_gi.linear_depth.is_valid() && current_screen_gi.radiance.is_valid());
	}
	// Submersion alone cannot exclude front faces of displaced or overlapping water.
	// Only an empty or unshaded list guarantees zero prepass coverage and zero history.
	if (water_pyramid && (!strictly_submerged || has_shaded_water)) {
		auto *rd = RD::get_singleton();
		if (lake_found && lake_layers && !lake_conflict && WaterRenderContract::lake_ppr(rb_data->draw_budget.pyramid.active, quality.resolved_water_tier(), rb_data->draw_budget.budget_level)) {
			const Transform3D &camera = p_render_data->scene_data->cam_transform;
			Vector3 up = camera.basis[1];
			LocalVector<float> bounds;
			if (lake_layers != UINT32_MAX) {
				// Preserve main-view occlusion. If two differently masked owners
				// overlap at a depth sample, defer that sample to the reflection cascade.
				HashSet<GeometryInstanceAngeUnified *> seen;
				for (auto list : { RENDER_LIST_OPAQUE, RENDER_LIST_CUSTOM_FORWARD }) {
					for (const auto *surface : render_list[list].elements) {
						auto *owner = surface->owner;
						if (seen.has(owner)) {
							continue;
						}
						seen.insert(owner);
						const AABB &box = owner->transformed_aabb;
						const Vector3 end = box.get_end();
						for (float v : { float(box.position.x), float(box.position.y), float(box.position.z),
									 float(bool(owner->layer_mask & lake_layers)), float(end.x), float(end.y), float(end.z), 0.f }) {
							bounds.push_back(v);
						}
					}
				}
			}
			if (lake_layers == UINT32_MAX || !bounds.is_empty()) {
				RENDER_TIMESTAMP("Water Lake PPR");
				lake_reflection = hybrid_gi.project_lake(rb, rb_data->screen_history,
						Vector4(up.x, up.y, up.z, camera.origin.y - lake_y), bounds);
				rb_data->water_budget.lake_projected();
			}
		}
		RENDER_TIMESTAMP("Water Prepass");
		auto &refl = rb_data->water_reflections;
		const auto &cache = rb_data->screen_history.cache;
		RenderPassUsetKey key;
		_build_base_render_pass_uset_key(key, scene_shader.default_shader_rd, RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true, 0, false);
		auto prepass_version = SceneShaderAngeUnified::SHADER_VERSION_WATER_PREPASS;
		if (strictly_submerged && refl.dispatch.is_valid()) {
			// Use the prepass layout so RD tracks the fragment write before indirect reads.
			prepass_version = SceneShaderAngeUnified::SHADER_VERSION_WATER_PREPASS_INDIRECT;
			key.shader_rd = alpha_elements[0]->shader->get_shader_variant(prepass_version, false);
			key.water_dispatch = refl.dispatch;
			const uint32_t args[4] = { 0, uint32_t((refl.size.y + 7) / 8), 1, uint32_t((refl.size.x + 7) / 8) };
			rd->buffer_update(refl.dispatch, 0, sizeof(args), args);
		}
		key.water_hiz = cache.depth_mip[cache.produced_slot][0];
		RID pre_set = _resolve_cached_render_pass_uset(key, RP_USET_MEMO_WATER_PREPASS_BUCKET, samplers);
		RenderListParameters pre(alpha_elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), water_count, reverse_cull,
				PASS_MODE_COLOR_TRANSPARENT, pre_set, base_specialization, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier,
				p_render_data->scene_data->screen_mesh_lod_threshold, 1, 0, true);
		pre.water_prepass_version = prepass_version;
		pre.lake_ppr = lake_reflection.is_valid();
		pre.subpass = 0;
		pre.framebuffer_format = rd->framebuffer_get_format(refl.framebuffer);
		const Color clear_water[2] = { Color(0, 0, 0, 0), Color(0, 0, 0, 0) };
		auto pre_list = rd->draw_list_begin(refl.framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_COLOR_1 | RD::DRAW_CLEAR_DEPTH,
				{ clear_water, 2 }, 0.0f);
		_render_list(pre_list, pre.framebuffer_format, &pre, 0, water_count);
		rd->draw_list_end();
		RealtimeHybridGI::WaterRayInputs rt;
		if (rt_count) {
			rt = { water_rt.get_tlas(), water_rt.get_materials(), key.scene_ubo, key.rad, key.next_rad,
				light_storage->get_directional_light_buffer(), key.dsh_tex, scene_shader.shadow_sampler, key.voxel_probes };
		}
		water_reflection_guide = refl.water_pre_normal_rough;
		RID lake_for_trace = lake_reflection.is_valid() ? lake_reflection : texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		water_reflection_resolved = hybrid_gi.reflect_water(refl, cache, water_scene_color_full, lake_for_trace, unified_params_ubo,
				key.voxel_geom, key.voxel_params, current_screen_gi, rt, key.water_dispatch);
		if (rt_count) {
			rb_data->water_budget.traced_water(rt_count);
		}
	}
	if (water_pyramid) {
		water_timestamp(SNAME("< Water opaque pyramid"));
		RD::get_singleton()->draw_command_end_label();
	}
	transparent_hiz = RID();
	water_maps = {};
	if (ultra && separate_transparents && has_alpha && scene_state.used_lake && !is_multiview) {
		RENDER_TIMESTAMP("Unified WaterFFT & Planar");
		const RID opaque_depth = use_msaa || !scene_state.lake_cull_safe ? RID() : rb->get_depth_texture(0);
		water_maps = water_fft.render(p_render_data, scene_state.lake_bounds, scene_state.lake_cull_aabb, opaque_depth, time);
	} else if (rb->has_texture(SNAME("ultra_water"), SNAME("spectrum"))) {
		rb->clear_context(SNAME("ultra_water"));
	}
	if (separate_transparents && has_alpha && scene_state.used_linear_hiz && !is_multiview) {
		RENDER_TIMESTAMP("Unified TransparentHiZ");
		transparent_hiz = hybrid_gi.prepare_transparent_depth(rb,
				rb->get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH, 0, 0), p_render_data->scene_data->get_cam_projection());
	}
	if (separate_transparents) {
		// MSAA also resolves scene color and possibly depth here. Never elide that pass.
		// Key the clear by RID because the temporal context can be recreated independently.
		const bool empty_reactive = using_engine_taau && !use_msaa && cache_clears &&
				!has_alpha && !scene_state.has_reactive_opaque && !has_translucent_flora();
		RID empty_mask = empty_reactive ? RendererRD::MobileTAAU::reactive_mask(rb) : RID();
		const bool reuse_clear = empty_mask.is_valid() && empty_mask == rb_data->cleared_reactive_mask;
		if (!reuse_clear && (using_engine_taau || has_alpha)) {
			RENDER_TIMESTAMP("Unified: Transparents+Reactive");
			RID fb = using_engine_taau ? RendererRD::MobileTAAU::reactive_framebuffer(rb, resolve_depth) : rb_data->get_single_forward_fb(resolve_depth);
			RD::FramebufferFormatID fb_fmt = RD::get_singleton()->framebuffer_get_format(fb);
			if (spatial_view) {
				spatial_view->alpha = { fb_fmt, 0u, using_engine_taau };
			}
			if (!is_reflection_probe && p_render_data->scene_data->view_count == 1 && rb.is_valid() && !_is_auxiliary_warmup_viewport_size(rb->get_internal_size())) {
				if (using_engine_taau) {
					last_external_reactive_fb_format = fb_fmt;
				} else {
					last_external_reactive_fb_format = RD::INVALID_FORMAT_ID;
					last_external_transparent_fb_format = fb_fmt;
					last_external_transparent_subpass = 0u;
				}
			}

			const bool capture_vfx_frag_ts = capture_vfx_frag_ts_base && render_list[RENDER_LIST_ALPHA].has_external_surfaces;
			const uint32_t alpha_total = render_list[RENDER_LIST_ALPHA].elements.size();
			uint32_t post_alpha_split_idx = UINT32_MAX;
			bool has_pre_split_screen_read = false;
			if (scene_state.used_screen_texture && has_alpha && !is_reflection_probe) {
				for (uint32_t ai = 0; ai < alpha_total; ++ai) {
					const GeometryInstanceSurfaceDataCache *el = render_list[RENDER_LIST_ALPHA].elements[ai];
					if (!el) {
						continue;
					}
					const bool reads_screen = (el->shader && el->shader->uses_screen_texture) ||
							(el->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE) != 0;
					if (!reads_screen) {
						continue;
					}
					if (ai < water_count || el->sort.priority < kPostAlphaScreenCopyPriority) {
						has_pre_split_screen_read = true;
					} else if (post_alpha_split_idx == UINT32_MAX) {
						post_alpha_split_idx = ai;
					}
				}
				if (post_alpha_split_idx <= water_count || post_alpha_split_idx >= alpha_total) {
					if (post_alpha_split_idx == water_count) {
						has_pre_split_screen_read = true;
					}
					post_alpha_split_idx = UINT32_MAX;
				}
			}
			const bool has_post_alpha_split = (post_alpha_split_idx != UINT32_MAX) && !is_reflection_probe;
			if (scene_state.used_screen_texture && !screen_texture_copied_pre_transparent && (!has_post_alpha_split || has_pre_split_screen_read)) {
				ensure_screen_texture_mobile();
				copy_screen_texture_mobile("Copy Screen Texture");
				screen_texture_copied_pre_transparent = true;
			}
			const bool can_use_half_res_now = prepare_external_color && !using_engine_taau &&
					render_list[RENDER_LIST_ALPHA].has_external_surfaces &&
					!is_reflection_probe && !is_multiview && !use_msaa &&
					rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED &&
					rb_data.is_valid() && p_render_data->scene_data->view_count == 1 &&
					p_render_data->render_region == Rect2() &&
					!rb->is_dynamic_resolution_active() &&
					screen_size == rb->get_internal_size() &&
					alpha_total > water_count;

			uint32_t half_res_count = 0;
			LocalVector<uint8_t> half_flags;
			if (can_use_half_res_now) {
				RendererRD::ParticlesStorage *ps = RendererRD::ParticlesStorage::get_singleton();
				auto is_active_half_res_alpha = [&](const GeometryInstanceSurfaceDataCache *p_el) -> bool {
					if (!_is_half_res_alpha_surface(p_el)) {
						return false;
					}
					// Match the pre-opaque dormant/depth-read gate so zero-live volumetric
					// emitters never allocate half-res buffers or run full-screen bilateral upsample.
					if (p_el->owner && p_el->owner->instance_count == 0 &&
							p_el->external_surface.get_profile() != RendererRD::ExternalOutputConfig::INDEXED_144) {
						return false;
					}
					if ((p_el->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE) &&
							ps && !p_el->external_surface.is_empty() && p_el->owner && p_el->owner->data &&
							p_el->owner->data->base_type == RSE::INSTANCE_PARTICLES) {
						bool ext_screen_tex = false;
						bool ext_depth_tex = false;
						ps->particles_external_query_owner_framebuffer_reads(p_el->owner->data->base, ext_screen_tex, ext_depth_tex);
						if (!ext_depth_tex) {
							return false;
						}
					}
					return true;
				};
				for (uint32_t ai = water_count; ai < alpha_total; ++ai) {
					if (is_active_half_res_alpha(render_list[RENDER_LIST_ALPHA].elements[ai])) {
						if (half_flags.is_empty()) {
							half_flags.resize(alpha_total - water_count);
							memset(half_flags.ptr(), 0, alpha_total - water_count);
						}
						half_flags[ai - water_count] = 1u;
						++half_res_count;
					}
				}
			}

			RID half_fb;
			RID half_color_tex;
			RID half_depth_tex;
			RID half_depth_fb;
			Size2i half_size;
			RD::FramebufferFormatID half_fb_fmt = RD::INVALID_FORMAT_ID;
			NativePassSelection half_native_pass;
			bool has_half_res_run = false;
			if (half_res_count > 0) {
				half_fb = rb_data->ensure_half_res_alpha_fb(half_color_tex, half_depth_tex, half_depth_fb, half_size);
				if (half_fb.is_valid()) {
					half_fb_fmt = RD::get_singleton()->framebuffer_get_format(half_fb);
				}
				has_half_res_run = half_fb.is_valid() && half_color_tex.is_valid() && half_depth_tex.is_valid() && half_depth_fb.is_valid() &&
						((depth_copied_this_frame && rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)) || rb->get_depth_texture(0).is_valid() || rb->get_depth_texture().is_valid()) &&
						_select_native_pass(PASS_MODE_COLOR_TRANSPARENT, 1, false, half_fb_fmt, 0u, half_native_pass, false);
			}

			if (has_half_res_run) {
				// 1. Draw leading single-layer water prefix [0, water_count) full-res on fb first.
				if (water_count > 0) {
					if (time_alpha_pass) {
						water_timestamp(SNAME("> Water surface"));
					}
					RID water_rp_set = _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true);
					RenderListParameters water_base_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), water_count, reverse_cull, PASS_MODE_COLOR_TRANSPARENT, water_rp_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, 1, 0, true);
					water_base_params.allow_reflection_probes = quality.local_reflections;
					water_base_params.framebuffer_format = fb_fmt;
					water_base_params.subpass = 0;
					water_base_params.water_zbin = &tile_lights;
					water_base_params.fused_format = fused_format;
					water_base_params.fused_subpass = fused_subpass;
					water_base_params.forward_features = base_forward_features;
					water_base_params.base_specialization.use_light_projector = tile_lights.projector;
					water_base_params.base_specialization.use_light_soft_shadows = tile_lights.has_light_size;
					water_base_params.base_specialization.omni_lights = SceneShaderAngeUnified::shader_count_for(tile_lights.types & 1u);
					water_base_params.base_specialization.spot_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 1) & 1u);
					water_base_params.base_specialization.area_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 2) & 1u);
					RD::DrawListID water_dl = RD::get_singleton()->draw_list_begin(fb, RD::DRAW_DEFAULT_ALL | stencil_flags, Vector<Color>(), 1.0f, 0, p_render_data->render_region);
					draw_water_prefix(water_dl, fb_fmt, water_base_params);
					RD::get_singleton()->draw_list_end();
					if (time_alpha_pass) {
						water_timestamp(SNAME("< Water surface"));
					}
				}

				// 2. Capture VFX fragment begin timestamp outside any draw list.
				if (capture_vfx_frag_ts) {
					RD::get_singleton()->capture_timestamp("ange_vfx_frag_b");
				}

				// 3. Plan order-preserving runs and determine whether RB_TEX_BACK_DEPTH is actually
				// required this frame (skipping the full-res depth copy on mobile TBDR whenever
				// only standalone color-only composite runs and no shader reads DEPTH_TEXTURE).
#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
				constexpr uint32_t kMaxHalfResPasses = 2u;
#else
				constexpr uint32_t kMaxHalfResPasses = 3u;
#endif
				const float bilateral_z_near = p_render_data->scene_data->cam_projection.get_z_near();
				const float bilateral_z_far = p_render_data->scene_data->cam_projection.get_z_far();
				const bool bilateral_is_ortho = p_render_data->scene_data->cam_orthogonal;
				const bool invoke_flora_translucent = has_translucent_flora();
				bool flora_translucent_invoked = false;
				auto invoke_flora_translucent_in_draw_list = [&](RD::DrawListID p_draw_list) {
					if (!invoke_flora_translucent || flora_translucent_invoked) {
						return;
					}
					rb->get_flora_subpass_resolve_callback().call(int64_t(p_draw_list), int64_t(fb_fmt), -2 - int64_t(RD::get_singleton()->draw_list_get_current_pass()), p_render_data, false, flora_has_velocity);
					flora_translucent_invoked = true;
				};

				LocalVector<AlphaDrawRun> alpha_runs;
				uint32_t split_run_idx = UINT32_MAX;
				if (has_post_alpha_split) {
					LocalVector<AlphaDrawRun> pre_runs;
					LocalVector<AlphaDrawRun> post_runs;
					const uint32_t pre_count = post_alpha_split_idx - water_count;
					const uint32_t post_count = alpha_total - post_alpha_split_idx;
					plan_order_preserving_alpha_runs(half_flags.ptr(), pre_count, kMaxHalfResPasses, pre_runs);
					plan_order_preserving_alpha_runs(half_flags.ptr() + pre_count, post_count, kMaxHalfResPasses, post_runs);
					for (uint32_t i = 0; i < pre_runs.size(); ++i) {
						alpha_runs.push_back(pre_runs[i]);
					}
					split_run_idx = alpha_runs.size();
					for (uint32_t i = 0; i < post_runs.size(); ++i) {
						AlphaDrawRun pr = post_runs[i];
						pr.start += pre_count;
						alpha_runs.push_back(pr);
					}
				} else {
					plan_order_preserving_alpha_runs(half_flags.ptr(), alpha_total - water_count, kMaxHalfResPasses, alpha_runs);
				}
				uint32_t last_non_empty_run_idx = UINT32_MAX;
				bool has_full_res_after_half_res = false;
				{
					bool seen_half = false;
					for (uint32_t ri = 0; ri < alpha_runs.size(); ++ri) {
						if (alpha_runs[ri].count == 0) {
							continue;
						}
						last_non_empty_run_idx = ri;
						if (alpha_runs[ri].use_half_res) {
							seen_half = true;
						} else if (seen_half) {
							has_full_res_after_half_res = true;
						}
					}
				}

				const bool can_fuse_half_res_composite =
						fb.is_valid() &&
						fb_fmt != RD::INVALID_FORMAT_ID &&
						!using_engine_taau &&
						!is_multiview &&
						!use_msaa &&
						p_render_data->scene_data->view_count == 1 &&
						rb->get_view_count() == 1 &&
						rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED &&
						rb->get_vrs_mode() == RSE::VIEWPORT_VRS_DISABLED &&
						!rb->has_texture(RB_SCOPE_VRS, RB_TEXTURE) &&
						RD::get_singleton()->framebuffer_format_get_texture_samples(fb_fmt, 0) == RD::TEXTURE_SAMPLES_1;

				// Resolve the 1-attachment color-only composite FB upfront so we can prove whether
				// standalone bilateral composite avoids attaching RB_TEX_DEPTH (zero feedback hazard).
				RID color_only_fb;
				if (rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED && rb->get_view_count() == 1) {
					RID color_only_tex = rb->get_internal_texture();
					if (color_only_tex.is_valid()) {
						color_only_fb = FramebufferCacheRD::get_singleton()->get_cache(color_only_tex);
					}
				}

				// Water prefix writes hardware Z to RB_TEX_DEPTH, invalidating any pre-water back-depth copy.
				bool has_valid_back_depth = depth_copied_this_frame && (water_count == 0) && rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH);
				if (!has_valid_back_depth) {
					const bool need_back_depth_copy = use_msaa || !color_only_fb.is_valid() || scene_state.used_depth_texture ||
							(can_fuse_half_res_composite && (invoke_flora_translucent || has_full_res_after_half_res));
					if (need_back_depth_copy) {
						_render_buffers_ensure_depth_texture(p_render_data);
						_render_buffers_copy_depth_texture(p_render_data, false);
						has_valid_back_depth = rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH);
					}
				}

				// Never read a stale RB_TEX_BACK_DEPTH from a prior frame when !has_valid_back_depth.
				RID full_back_depth_tex = has_valid_back_depth
						? rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)
						: RID();
				RID raw_scene_depth_tex = rb->get_depth_texture(0);
				if (raw_scene_depth_tex.is_null()) {
					raw_scene_depth_tex = rb->get_depth_texture();
				}
				RID src_depth_tex = full_back_depth_tex.is_valid()
						? full_back_depth_tex
						: raw_scene_depth_tex;

				auto build_alpha_rp_uset = [&](RID p_scene_ubo_override = RID()) -> RID {
					if (water_pyramid) {
						RenderPassUsetKey key;
						_build_base_render_pass_uset_key(key, scene_shader.default_shader_rd, RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true, 0, false);
						if (p_scene_ubo_override.is_valid()) {
							key.scene_ubo = p_scene_ubo_override;
						}
						const auto &cache = rb_data->screen_history.cache;
						if (lake_reflection.is_valid()) {
							key.lake_reflection = lake_reflection;
						}
						key.water_depth = cache.produced_depth;
						key.water_hiz = cache.depth_tex[cache.produced_slot];
						key.water_radiance = cache.radiance_tex[cache.produced_slot];
						if (water_reflection_resolved.is_valid()) {
							key.water_reflection_resolved = water_reflection_resolved;
							key.water_reflection_guide = water_reflection_guide;
						}
						key.water_scene_color_full = water_scene_color_full;
						// Keep full-res and half-res water_pyramid alpha uniform sets in distinct
						// dedicated 2-way ping-pong buckets outside the hashed range so alternating
						// produced_slot (0/1) hits 100% with zero hash-bucket collisions.
						const uint32_t water_bucket = p_scene_ubo_override.is_valid() ? RP_USET_MEMO_WATER_HALF_RES_BUCKET : RP_USET_MEMO_WATER_BUCKET;
						return _resolve_cached_render_pass_uset(key, water_bucket, samplers);
					}
					if (p_scene_ubo_override.is_valid()) {
						return _get_cached_render_pass_uniform_set(scene_shader.default_shader_rd, RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true, 0u, false, p_scene_ubo_override);
					}
					return _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, false, radiance_texture, samplers, true);
				};
				RID full_rp_uniform_set;
				RID half_scene_ubo = _setup_half_res_scene_ubo(p_render_data, half_size);
				RID half_rp_uniform_set = build_alpha_rp_uset(half_scene_ubo);

				// 4. Execute order-preserving alpha runs across [water_count, alpha_total).
				struct PendingHalfResComposite {
					bool active = false;
					bool use_bilateral = false;
					RID half_color;
					RID half_depth;
					RID full_back_depth;
					Size2i composite_half_size;
					float z_near = 0.05f;
					float z_far = 4000.0f;
					bool is_orthogonal = false;
				};
				PendingHalfResComposite pending_fused_half_res_composite;

				// Structural safety gate: fused composite into fb (which attaches RB_TEX_DEPTH)
				// is only permitted when RB_TEX_BACK_DEPTH was copied this frame.
				const bool allow_fused_half_res_composite = can_fuse_half_res_composite && has_valid_back_depth;

				auto composite_in_open_draw_list = [&](RD::DrawListID p_draw_list, PendingHalfResComposite &p_pending) {
					if (!p_pending.active) {
						return;
					}
					RD::get_singleton()->draw_command_begin_label("Half-Res Composite (Fused)");
					if (p_pending.use_bilateral && has_valid_back_depth && p_pending.full_back_depth.is_valid() && p_pending.half_depth.is_valid()) {
						copy_effects->composite_premul_bilateral_in_draw_list(p_draw_list, fb_fmt, p_pending.half_color, p_pending.half_depth, p_pending.full_back_depth, p_pending.composite_half_size, p_pending.z_near, p_pending.z_far, p_pending.is_orthogonal);
					} else {
						copy_effects->composite_premul_in_draw_list(p_draw_list, fb_fmt, p_pending.half_color);
					}
					RD::get_singleton()->draw_command_end_label();
					p_pending.active = false;
				};

				auto flush_standalone_half_res_composite = [&](PendingHalfResComposite &p_pending) {
					if (!p_pending.active) {
						return;
					}
					// Use a 1-attachment color-only framebuffer when non-MSAA so mobile TBDR GPUs
					// do not load/store full-res depth out of tile memory during bilateral composite,
					// and so sampling RB_TEX_DEPTH directly has zero attachment overlap.
					RID composite_fb = color_only_fb.is_valid() ? color_only_fb : fb;
					const bool composite_attaches_scene_depth = (composite_fb == fb);
					if (p_pending.use_bilateral && (!composite_attaches_scene_depth || has_valid_back_depth) && p_pending.full_back_depth.is_valid() && p_pending.half_depth.is_valid()) {
						copy_effects->composite_premul_bilateral_to_fb(p_pending.half_color, p_pending.half_depth, p_pending.full_back_depth, p_pending.composite_half_size, p_pending.z_near, p_pending.z_far, p_pending.is_orthogonal, composite_fb, p_render_data->render_region);
					} else {
						copy_effects->composite_premul_to_fb(p_pending.half_color, composite_fb, p_render_data->render_region);
					}
					p_pending.active = false;
				};

				bool half_depth_needs_downsample = true;
				bool back_depth_needs_refresh = false;
				for (uint32_t ri = 0; ri < alpha_runs.size(); ++ri) {
					if (has_post_alpha_split && ri == split_run_idx) {
						if (pending_fused_half_res_composite.active) {
							flush_standalone_half_res_composite(pending_fused_half_res_composite);
						}
						ensure_screen_texture_mobile();
						copy_screen_texture_mobile("Copy Post-Translucency Screen Texture");
					}
					AlphaDrawRun run = alpha_runs[ri];
					run.start += water_count;
					if (run.count == 0) {
						continue;
					}
					const bool is_final_run = (ri == last_non_empty_run_idx);
					if (run.use_half_res) {
						if (pending_fused_half_res_composite.active) {
							flush_standalone_half_res_composite(pending_fused_half_res_composite);
						}
						RD::get_singleton()->draw_command_begin_label("Half-Res Translucent Particles Run");
						if (back_depth_needs_refresh) {
							if (has_valid_back_depth) {
								_render_buffers_copy_depth_texture(p_render_data, false);
								full_back_depth_tex = rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)
										? rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)
										: RID();
								src_depth_tex = full_back_depth_tex.is_valid() ? full_back_depth_tex : raw_scene_depth_tex;
							}
							back_depth_needs_refresh = false;
						}
						if (half_depth_needs_downsample) {
							if (src_depth_tex.is_valid()) {
								copy_effects->copy_depth_to_fb(src_depth_tex, half_depth_fb);
							}
							half_depth_needs_downsample = false;
						}
						RenderListParameters half_params(render_list[RENDER_LIST_ALPHA].elements.ptr() + run.start, render_list[RENDER_LIST_ALPHA].element_info.ptr() + run.start, run.count, reverse_cull, PASS_MODE_COLOR_TRANSPARENT, half_rp_uniform_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, 1, run.start, true);
						half_params.allow_reflection_probes = quality.local_reflections;
						half_params.framebuffer_format = half_fb_fmt;
						half_params.subpass = 0;
						half_params.native_pass = half_native_pass;
						half_params.external_prepared_render_data = p_render_data;
						half_params.half_res_alpha = true;
						half_params.water_zbin = &tile_lights;
						half_params.forward_features = base_forward_features;
						half_params.base_specialization.use_light_projector = tile_lights.projector;
						half_params.base_specialization.use_light_soft_shadows = tile_lights.has_light_size;
						half_params.base_specialization.omni_lights = SceneShaderAngeUnified::shader_count_for(tile_lights.types & 1u);
						half_params.base_specialization.spot_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 1) & 1u);
						half_params.base_specialization.area_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 2) & 1u);
						_prepare_external_color(half_params);

						Vector<Color> clear_transparent;
						clear_transparent.push_back(Color(0.0f, 0.0f, 0.0f, 0.0f));
						RD::DrawListID half_dl = RD::get_singleton()->draw_list_begin(half_fb, RD::DRAW_CLEAR_COLOR_0, clear_transparent, 1.0f, 0, Rect2());
						_render_list(half_dl, half_fb_fmt, &half_params, 0, half_params.element_count);
						RD::get_singleton()->draw_list_end();

						PendingHalfResComposite composite_req;
						composite_req.active = true;
						composite_req.use_bilateral = src_depth_tex.is_valid() && half_depth_tex.is_valid();
						composite_req.half_color = half_color_tex;
						composite_req.half_depth = half_depth_tex;
						composite_req.full_back_depth = src_depth_tex;
						composite_req.composite_half_size = half_size;
						composite_req.z_near = bilateral_z_near;
						composite_req.z_far = bilateral_z_far;
						composite_req.is_orthogonal = bilateral_is_ortho;

						bool next_is_full_res_run = false;
						for (uint32_t nj = ri + 1; nj < alpha_runs.size(); ++nj) {
							if (has_post_alpha_split && nj == split_run_idx) {
								break;
							}
							if (alpha_runs[nj].count == 0) {
								continue;
							}
							next_is_full_res_run = !alpha_runs[nj].use_half_res;
							break;
						}

						if (allow_fused_half_res_composite && next_is_full_res_run) {
							pending_fused_half_res_composite = composite_req;
						} else if (allow_fused_half_res_composite && is_final_run && invoke_flora_translucent) {
							RD::DrawListID fused_dl = RD::get_singleton()->draw_list_begin(fb, RD::DRAW_DEFAULT_ALL | stencil_flags, Vector<Color>(), 1.0f, 0, p_render_data->render_region);
							composite_in_open_draw_list(fused_dl, composite_req);
							invoke_flora_translucent_in_draw_list(fused_dl);
							RD::get_singleton()->draw_list_end();
						} else {
							flush_standalone_half_res_composite(composite_req);
						}
						RD::get_singleton()->draw_command_end_label();
					} else {
						if (full_rp_uniform_set.is_null()) {
							full_rp_uniform_set = build_alpha_rp_uset();
						}
						RenderListParameters full_params(render_list[RENDER_LIST_ALPHA].elements.ptr() + run.start, render_list[RENDER_LIST_ALPHA].element_info.ptr() + run.start, run.count, reverse_cull, PASS_MODE_COLOR_TRANSPARENT, full_rp_uniform_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, 1, run.start, true);
						full_params.allow_reflection_probes = quality.local_reflections;
						full_params.framebuffer_format = fb_fmt;
						full_params.subpass = 0;
						full_params.water_zbin = &tile_lights;
						full_params.fused_format = fused_format;
						full_params.fused_subpass = fused_subpass;
						full_params.forward_features = base_forward_features;
						full_params.base_specialization.use_light_projector = tile_lights.projector;
						full_params.base_specialization.use_light_soft_shadows = tile_lights.has_light_size;
						full_params.base_specialization.omni_lights = SceneShaderAngeUnified::shader_count_for(tile_lights.types & 1u);
						full_params.base_specialization.spot_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 1) & 1u);
						full_params.base_specialization.area_lights = SceneShaderAngeUnified::shader_count_for((tile_lights.types >> 2) & 1u);
						if (!_select_native_pass(full_params.pass_mode, full_params.view_count, false, fb_fmt, 0u, full_params.native_pass, false)) {
							flush_standalone_half_res_composite(pending_fused_half_res_composite);
							ERR_PRINT("Invalid native pass selection for full-res alpha run.");
							continue;
						}
						full_params.external_prepared_render_data = p_render_data;
						_prepare_external_color(full_params);

						RD::DrawListID full_dl = RD::get_singleton()->draw_list_begin(fb, RD::DRAW_DEFAULT_ALL | stencil_flags, Vector<Color>(), 1.0f, 0, p_render_data->render_region);
						composite_in_open_draw_list(full_dl, pending_fused_half_res_composite);
						_render_list(full_dl, fb_fmt, &full_params, 0, full_params.element_count);
						if (is_final_run && invoke_flora_translucent) {
							invoke_flora_translucent_in_draw_list(full_dl);
						}
						RD::get_singleton()->draw_list_end();

						for (uint32_t ei = run.start; ei < run.start + run.count; ++ei) {
							const GeometryInstanceSurfaceDataCache *el = render_list[RENDER_LIST_ALPHA].elements[ei];
							if (el && el->shader && el->shader->writes_color_depth()) {
								half_depth_needs_downsample = true;
								back_depth_needs_refresh = true;
								break;
							}
						}
					}
				}
				DEV_ASSERT(!pending_fused_half_res_composite.active);
				if (pending_fused_half_res_composite.active) {
					flush_standalone_half_res_composite(pending_fused_half_res_composite);
				}

				// 5. Dedicated half_res_uniform_buffers never mutated scene_state.uniform_buffers
				//    or p_render_data->scene_data->get_uniform_buffer(), so full-res SceneData UBO
				//    remains active for all subsequent passes without a redundant restore upload.

				// 6. Capture VFX fragment end timestamp outside any draw list.
				if (capture_vfx_frag_ts) {
					RD::get_singleton()->capture_timestamp("ange_vfx_frag_e");
				}

				if (invoke_flora_translucent && !flora_translucent_invoked) {
					rb->get_flora_subpass_resolve_callback().call(int64_t(0), int64_t(fb_fmt), int64_t(-2), p_render_data, false, flora_has_velocity);
				}
			} else {
				if (time_alpha_pass) {
					const bool flora = use_flora_tile_vis && rb->has_flora_translucent();
					if (water_count == alpha_elements.size() && !flora) {
						water_timestamp(SNAME("> Water surface"));
					} else {
						// Reuse the projection scratch after routing. Account for the
						// external translucent Flora list as one draw group without bounds.
						water_area.clear();
						const Transform3D view = p_render_data->scene_data->cam_transform.affine_inverse();
						for (uint32_t i = water_count; i < alpha_elements.size(); ++i) {
							(void)add_water_bounds(water_area, alpha_elements[i]->owner->transformed_aabb, view, p_render_data->scene_data->cam_projection);
						}
						const double area = rb_data->draw_budget.coverage;
						const double other = water_area.fraction() + (flora ? area / water_count : 0.0);
						water_timestamp("> Water mixed " + String::num(area > 0 ? area / (area + other) : 0.0, 8));
					}
				}
				if (prepare_external_color && has_alpha) {
					prepare_external_list(RENDER_LIST_ALPHA, PASS_MODE_COLOR_TRANSPARENT, fb_fmt, 0u, false, using_engine_taau, water_count);
				}
				if (capture_vfx_frag_ts) {
					RD::get_singleton()->capture_timestamp("ange_vfx_frag_b");
				}
				RD::DrawListID dl = RD::get_singleton()->draw_list_begin(fb, (using_engine_taau ? RD::DRAW_CLEAR_COLOR_1 : RD::DRAW_DEFAULT_ALL) | stencil_flags, using_engine_taau ? Vector<Color>({ Color(), Color(0, 0, 0, 0) }) : Vector<Color>(), 1.0f, 0, p_render_data->render_region);
				if (using_engine_taau && scene_state.has_reactive_opaque) {
					auto draw_reactive_opaque = [&](RenderListType p_list) {
						if (render_list[p_list].elements.is_empty()) {
							return;
						}
						RID rp_set = resolve_main_rp_uset(scene_shader.default_shader_rd, p_list, false);
						RenderListParameters params(render_list[p_list].elements.ptr(), render_list[p_list].element_info.ptr(), render_list[p_list].elements.size(), reverse_cull, PASS_MODE_REACTIVE_OPAQUE, rp_set, base_specialization, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, false);
						params.framebuffer_format = fb_fmt;
						_render_list(dl, fb_fmt, &params, 0, params.element_count);
					};
					draw_reactive_opaque(RENDER_LIST_OPAQUE);
					draw_reactive_opaque(RENDER_LIST_CUSTOM_FORWARD);
				}
				if (has_post_alpha_split) {
					draw_transparents(dl, fb_fmt, 0, true, water_count, post_alpha_split_idx, true, false);
					RD::get_singleton()->draw_list_end();
					ensure_screen_texture_mobile();
					copy_screen_texture_mobile("Copy Post-Translucency Screen Texture");
					RD::DrawListID dl_post = RD::get_singleton()->draw_list_begin(fb, RD::DRAW_DEFAULT_ALL | stencil_flags, Vector<Color>(), 1.0f, 0, p_render_data->render_region);
					draw_transparents(dl_post, fb_fmt, 0, true, post_alpha_split_idx, alpha_total, false, true);
					RD::get_singleton()->draw_list_end();
					if (dl_post == RD::INVALID_ID) {
						dl = RD::INVALID_ID;
					}
				} else {
					draw_transparents(dl, fb_fmt, 0, true);
					RD::get_singleton()->draw_list_end();
				}
				if (capture_vfx_frag_ts) {
					RD::get_singleton()->capture_timestamp("ange_vfx_frag_e");
				}
				if (dl == RD::INVALID_ID) {
					empty_mask = RID();
				}
				if (time_alpha_pass) {
					water_timestamp(SNAME("< Water surface"));
				}
			}
		} else if (use_flora_tile_vis && rb->has_flora_translucent()) {
			draw_transparents(0, 0, 0, true);
		}
		if (scene_state.used_screen_texture && !screen_texture_copied_pre_transparent) {
			ensure_screen_texture_mobile();
			copy_screen_texture_mobile("Copy Screen Texture");
			screen_texture_copied_pre_transparent = true;
		}
		rb_data->cleared_reactive_mask = empty_mask;
		rb->set_reactive_mask_empty(empty_mask.is_valid());
	} else if (!is_reflection_probe) {
		rb_data->cleared_reactive_mask = RID();
	}

	// Flora Pre-Hi-Z reads previous-frame depth. On above-water water_pyramid frames, gbuf_depth[curr_depth_ping]
	// already holds full Opaque+Flora depth (non-discardable R32_SFLOAT) so Transparent & Water Surface keeps
	// depth store_op = DONT_CARE (saves +1.3..2.5 ms TBDR depth flush on Adreno 730 while preventing UB on Adreno 830).
	// Only preserve hardware RB_TEX_DEPTH when water_underside wrote depth or water_pyramid did not run.
	const bool saved_opaque_valid = water_pyramid && !is_multiview && copy_water_depth && water_depth_snapshot.is_valid();
	if (!is_reflection_probe && !use_msaa && use_flora_tile_vis && rb->has_depth_texture() &&
			(wrote_underside_depth || !saved_opaque_valid)) {
		RD::get_singleton()->preserve_attachment_depth(rb->get_depth_texture());
	}

	// Publish zero-copy depth source mode for next frame's FloraPreHiz:
	//   0|1: above-water water_pyramid -> sample non-discardable gbuf_depth[0|1] directly as u_prev_depth
	//   2|3: underwater water_underside -> sample preserved RB_TEX_DEPTH + gbuf_depth[0|1] for shadow exclusion
	//    -1: no water_pyramid -> sample preserved RB_TEX_DEPTH directly
	if (!is_reflection_probe && !is_multiview) {
		const StringName kFloraDepthModeMeta = SNAME("ange_flora_depth_mode");
		int mode = -1;
		if (saved_opaque_valid) {
			mode = (wrote_underside_depth ? 2 : 0) + int(rb_data->curr_depth_ping & 1u);
		}
		if (!rb->has_meta(kFloraDepthModeMeta) || int(rb->get_meta(kFloraDepthModeMeta)) != mode) {
			rb->set_meta(kFloraDepthModeMeta, mode);
		}
	}

	if (has_after_dof_alpha) {
		RENDER_TIMESTAMP("Unified: SepTrans Pass");
		if (use_msaa && !resolve_depth && !copy_depth) {
			_render_buffers_ensure_depth_texture(p_render_data);
			_render_buffers_copy_depth_texture(p_render_data, true, true);
		}
		RD::get_singleton()->draw_command_begin_label("Separate Translucency (After-DoF)");
		RID sep_fb = RendererRD::SeparateTranslucency::framebuffer(rb, use_msaa, resolve_depth);
		RD::FramebufferFormatID sep_fmt = RD::get_singleton()->framebuffer_get_format(sep_fb);
		if (prepare_external_color) {
			prepare_external_list(RENDER_LIST_ALPHA_AFTER_DOF, PASS_MODE_SEPARATE_TRANSLUCENCY, sep_fmt, 0u, false, false);
		}
		Vector<Color> sep_clears = { Color(0.0f, 0.0f, 0.0f, 0.0f), Color(1.0f, 1.0f, 1.0f, 1.0f) };
		RD::DrawListID sep_dl = RD::get_singleton()->draw_list_begin(sep_fb, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_COLOR_1 | stencil_flags, sep_clears, 0.0f, 0, p_render_data->render_region);
		RID rp_set = _setup_render_pass_uniform_set(RENDER_LIST_ALPHA_AFTER_DOF, p_render_data, is_multiview, radiance_texture, samplers, true);
		RenderListParameters params(render_list[RENDER_LIST_ALPHA_AFTER_DOF].elements.ptr(), render_list[RENDER_LIST_ALPHA_AFTER_DOF].element_info.ptr(), render_list[RENDER_LIST_ALPHA_AFTER_DOF].elements.size(), reverse_cull, PASS_MODE_SEPARATE_TRANSLUCENCY, rp_set, base_specialization, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, true);
		params.allow_reflection_probes = quality.local_reflections;
		params.forward_features = base_forward_features;
		params.framebuffer_format = sep_fmt;
		if (prepare_external_color && _select_native_pass(params.pass_mode, params.view_count, false, sep_fmt, 0u, params.native_pass)) {
			params.external_prepared_render_data = p_render_data;
		}
		_render_list(sep_dl, sep_fmt, &params, 0, params.element_count);
		RD::get_singleton()->draw_list_end();
		// Keep the full clear for standalone composition and other attachment readers.
		rb->set_separate_translucency_active(true);
		if (!is_multiview && !use_msaa && cache_clears && !has_translucent_flora() && screen_size == rb->get_internal_size()) {
			rb->set_sep_trans_rect(_separate_translucency_rect(*p_render_data->scene_data, screen_size));
		}
		RD::get_singleton()->draw_command_end_label();
	}

	if (tile_output) {
		rb_data->last_valid_depth_ping = rb_data->curr_depth_ping;
		rb_data->prev_frame_valid = false;
		rb_data->screen_history.valid = false;
		rb_data->last_resolved_color = RID();
		rb_data->last_resolved_depth = RID();
	}
	if (!tile_output && !is_reflection_probe && (!use_msaa || msaa_gi || using_engine_taau || motion_blur_active)) {
		// Sparse dynamic motion vectors (0 cost for static terrain/buildings; (-1, -1) sentinel derived inline by MobileTAAU):
		if (rb_data.is_valid() && motion_vectors_required) {
			if (has_override_velocity || (use_msaa && !resolve_depth && !motion_blur_active)) {
				rb_data->velocity_static_cleared = false;
			} else {
				const bool flora_populated = flora_has_velocity || velocity_cleared_by_flora_subpass;
				bool need_draw = scene_state.has_dynamic_opaque_motion || scene_state.has_moving_alpha_motion;
				if (!need_draw && scene_state.has_static_alpha_motion) {
					// Only TSR, ASR, DoF and motion blur have an explicit stationary sentinel path.
					// Native converters and the fragment upscaler reproject through depth.
					const auto &scene = *p_render_data->scene_data;
					bool stationary = rb_data->prev_frame_valid && scene.cam_transform == scene.prev_cam_transform &&
							scene.cam_projection == scene.prev_cam_projection;
					for (uint32_t eye = 0; stationary && eye < scene.view_count; ++eye) {
						stationary = scene.view_projection[eye] == scene.prev_view_projection[eye];
					}
					// Single-view motion subtracts jitter. Multiview writes the raw NDC delta.
					const bool auto_metal = fx.upscaler == ViewportPostFX::AUTO && RD::get_singleton()->has_feature(RD::SUPPORTS_METALFX_TEMPORAL);
					const bool implicit_zero = !using_engine_taau || (!auto_metal && (eff_upscaler == ViewportPostFX::TSR || eff_upscaler == ViewportPostFX::ASR));
					need_draw = !stationary || !implicit_zero || (is_multiview && scene.taa_jitter != scene.prev_taa_jitter) ||
							flora_populated || using_debug_mvs || ce_needs_mvs || !cache_clears || rb->uses_multisample_motion() ||
							rb->get_effective_internal_size() != rb->get_prev_effective_internal_size();
				}
				const bool need_clear = !flora_populated && (need_draw || !rb_data->velocity_static_cleared);
				if (need_clear || need_draw) {
					rb_data->velocity_static_cleared = false;
					RID mv_fb = rb_data->get_motion_vectors_fb(need_draw);
					if (mv_fb.is_valid()) {
						RENDER_TIMESTAMP("Unified: Motion Vectors");
						RD::get_singleton()->draw_command_begin_label("Render Dynamic Motion Vectors");
						Vector<Color> mv_clear = need_clear ? Vector<Color>({ Color(-1.0f, -1.0f, 0.0f, 0.0f) }) : Vector<Color>();
						BitField<RD::DrawFlags> mv_flags = need_clear ? BitField<RD::DrawFlags>(RD::DRAW_CLEAR_COLOR_0) : BitField<RD::DrawFlags>(RD::DRAW_DEFAULT_ALL);
						if (need_draw) {
							if (!uses_stencil) {
								mv_flags.set_flag(RD::DRAW_IGNORE_STENCIL);
							}
							auto fmt = RD::get_singleton()->framebuffer_get_format(mv_fb);
							if (prepare_external_color) {
								if (scene_state.has_dynamic_opaque_motion) {
									prepare_external_list(RENDER_LIST_OPAQUE, PASS_MODE_MOTION_VECTORS, fmt, 0u, false, false);
									if ((motion_blur_active || defer_fog || using_engine_taau || ce_needs_mvs || using_debug_mvs) && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
										prepare_external_list(RENDER_LIST_CUSTOM_FORWARD, PASS_MODE_MOTION_VECTORS, fmt, 0u, false, false);
									}
								}
							}
							auto list = RD::get_singleton()->draw_list_begin(mv_fb, mv_flags, mv_clear, 0.0f, 0u, p_render_data->render_region);
							auto draw_motion = [&](RenderListType p_list, bool p_alpha_only = false) {
								RenderList &surfaces = render_list[p_list];
								if (surfaces.elements.is_empty()) {
									return;
								}
								RID set = _setup_render_pass_uniform_set(p_list, nullptr, is_multiview, RID(), samplers);
								RenderListParameters params(surfaces.elements.ptr(), surfaces.element_info.ptr(), surfaces.elements.size(), reverse_cull, PASS_MODE_MOTION_VECTORS, set, base_specialization, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count);
								params.dynamic_motion_only = !p_alpha_only;
								params.alpha_motion_only = p_alpha_only;
								params.framebuffer_format = fmt;
								if (!p_alpha_only && prepare_external_color && _select_native_pass(PASS_MODE_MOTION_VECTORS, params.view_count, false, fmt, 0u, params.native_pass)) {
									params.external_prepared_render_data = p_render_data;
								}
								_render_list(list, fmt, &params, 0, params.element_count);
							};
							if (scene_state.has_dynamic_opaque_motion) {
								draw_motion(RENDER_LIST_OPAQUE);
								if ((motion_blur_active || defer_fog || using_engine_taau || ce_needs_mvs || using_debug_mvs) && !render_list[RENDER_LIST_CUSTOM_FORWARD].elements.is_empty()) {
									draw_motion(RENDER_LIST_CUSTOM_FORWARD);
								}
							}
							if (scene_state.has_moving_alpha_motion || scene_state.has_static_alpha_motion) {
								draw_motion(RENDER_LIST_ALPHA, true);
								draw_motion(RENDER_LIST_ALPHA_AFTER_DOF, true);
							}
							RD::get_singleton()->draw_list_end();
						} else {
							const auto list = RD::get_singleton()->draw_list_begin(mv_fb, mv_flags, mv_clear, 0.0f, 0u, p_render_data->render_region);
							RD::get_singleton()->draw_list_end();
							rb_data->velocity_static_cleared = list != RD::INVALID_ID && cache_clears && !rb->uses_multisample_motion();
						}
						RD::get_singleton()->draw_command_end_label();
					}
				}
				if (flora_populated) {
					rb_data->velocity_static_cleared = false;
				}
			}
		} else if (rb_data.is_valid()) {
			rb_data->velocity_static_cleared = false;
		}

		rb->set_velocity_static_cleared(rb_data->velocity_static_cleared);

		rb_data->last_resolved_color = rb->get_internal_texture();
		if (water_pyramid) {
			const auto &cache = rb_data->screen_history.cache;
			rb_data->last_resolved_color = cache.radiance_tex[cache.produced_slot];
		}
		rb_data->screen_history.input_frame = frame;
		rb_data->screen_history.projection = p_render_data->scene_data->get_cam_projection();
		rb_data->screen_history.camera = p_render_data->scene_data->cam_transform;
		rb_data->screen_history.color_uv_offset = Vector2();
		rb_data->screen_history.luminance_multiplier = water_pyramid ? 1.0f : rb->get_luminance_multiplier();
		// Screen GI consumes eye zero only. Retain the producing exposure across
		// the next begin_frame(), which can reseed or release the meter ring.
		rb_data->screen_history.exposure = RID();
		if (!water_pyramid && rb->get_view_count() == 1 && RendererRD::ExposureHistogram::display_texture(rb).is_valid()) {
			const StringName name = SNAME("history_exposure");
			if (!rb->has_texture(RB_SCOPE_ANGE_UNIFIED, name)) {
				rb->create_texture(RB_SCOPE_ANGE_UNIFIED, name, RD::DATA_FORMAT_R32G32B32A32_SFLOAT,
						RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT, RD::TEXTURE_SAMPLES_1, Size2i(1, 1), 1);
			}
			rb_data->screen_history.exposure = rb->get_texture(RB_SCOPE_ANGE_UNIFIED, name);
			RD::get_singleton()->texture_copy(RendererRD::ExposureHistogram::previous_eye(rb, 0), rb_data->screen_history.exposure,
					Vector3(), Vector3(), Vector3(1, 1, 1), 0, 0, 0, 0);
		}
		rb_data->last_valid_depth_ping = rb_data->curr_depth_ping;
		if (use_msaa) {
			rb_data->last_resolved_depth = copy_depth ? rb->get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH, 0, 0) : rb->get_depth_texture(0);
		} else {
			rb_data->last_resolved_depth = water_pyramid ? water_depth_snapshot : rb_data->get_depth_ping(rb_data->curr_depth_ping);
		}
		rb_data->prev_frame_valid = true;
		if (!use_msaa && rb_data->sdsm.requested) {
			rb_data->sdsm.requested = false;
			if (sample_opaque_depth) {
				_sample_shadow_depths(rb_data, rb_data->screen_history.projection, frame);
			}
		}
	}

	if (use_msaa && !msaa_gi && rb_data.is_valid()) {
		rb_data->prev_frame_valid = false;
		rb_data->velocity_static_cleared = false;
		rb_data->last_resolved_depth = RID();
		rb_data->screen_history.valid = false;
	}

	if (!is_reflection_probe && rb_data.is_valid()) {
		RENDER_TIMESTAMP("PostProcess & Tonemap");
		if (ce_has_post_transparent) {
			_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_TRANSPARENT, p_render_data);
		}
		RID scene_depth;
		bool dof_deferred = false;
		if ((motion_blur_active && has_override_velocity && use_msaa && !resolve_depth) || using_engine_taau || RSG::camera_attributes->camera_attributes_uses_dof(p_render_data->camera_attributes)) {
			if (use_msaa && !resolve_depth) {
				if (motion_blur_active && !copy_depth) {
					_render_buffers_ensure_depth_texture(p_render_data);
				}
				_render_buffers_copy_depth_texture(p_render_data, true, true);
			}
			scene_depth = use_msaa ? (resolve_depth ? rb->get_depth_texture() : rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)) : rb_data->get_depth_ping(rb_data->curr_depth_ping);
			if (_debug_draw_can_use_effects(get_debug_draw_mode())) {
				// Compute TSR eliminates raster GMEM drain into Glow on direct-to-Glow frames (-0.15..-0.25 ms on Adreno 830);
				// when active motion blur runs after TSR, raster TSR + DoF composite remains ~0.11 ms faster.
				const bool tsr_cam_static = p_render_data->scene_data->cam_transform == p_render_data->scene_data->prev_cam_transform &&
						p_render_data->scene_data->view_projection[0] == p_render_data->scene_data->prev_view_projection[0];
				const bool mb_will_run = motion_blur_active && (!tsr_cam_static || !rb->is_velocity_static_cleared());
				const bool want_defer_dof = using_engine_taau && !mb_will_run && mobile_taau && mobile_taau->will_fuse_dof_composite(rb, *p_render_data->scene_data, scene_depth);
				dof_deferred = bokeh_dof->process_pre_temporal(p_render_data, use_msaa && !resolve_depth, using_engine_taau, want_defer_dof);
			}
		}
		// Flora visibility and the compact custom-forward replay also write hardware Z.
		if (!hw_depth_input && using_engine_taau && !use_msaa && late_depth_writes) {
			// Only the separate R32F history needs a refresh from final hardware Z.
			RID fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(rb->get_view_count(), scene_depth);
			copy_effects->copy_to_fb_rect(rb->get_depth_texture(), fb, Rect2i(Point2i(), screen_size),
					false, false, false, false, RID(), is_multiview, false, false, false, Rect2(), 1.0f, false);
		}
		if (using_engine_taau && mobile_taau) {
			RENDER_TIMESTAMP("PostFX: Temporal Upscale");
			mobile_taau->process(rb, *p_render_data->scene_data, scene_depth,
					use_msaa ? RID() : rb_data->get_depth_ping(rb_data->curr_depth_ping ^ 1u), compact_export, time_step, dof_deferred ? bokeh_dof : nullptr);
			if (rb_data->prev_frame_valid && !water_pyramid) {
				rb_data->last_resolved_color = rb->get_taau_output_texture();
				rb_data->screen_history.color_uv_offset = -p_render_data->scene_data->taa_jitter * 0.5f;
			}
		}
		if (!tile_output) {
			_render_buffers_post_process_and_tonemap(p_render_data, use_msaa, motion_blur_active);
		}
		texture_storage->render_target_set_use_ign(rb->get_render_target(), quality.screen_quality == 0);
		_disable_clear_request(p_render_data);
		rb_data->tick_half_res_alpha_idle();
	}

	if (hw_depth_input && !discard_tile_depth && !preserve_main_depth && !using_engine_taau && !sample_opaque_depth) {
		// A late attachment can supersede an earlier sample. Zero-motion blur can also skip sampling entirely.
		RD::get_singleton()->texture_preserve_depth(rb->get_depth_texture());
	}
	_render_buffers_debug_draw(p_render_data);
	RENDER_TIMESTAMP("Unified Scene End");
	if (measure_water) {
		RD::get_singleton()->capture_timestamp(SNAME("Water budget frame end"));
	}
}

void RenderAngeUnified::_render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region, float p_exposure_normalization) {
	_ensure_3d_resources();
	_update_render_base_uniform_set();

	RenderSceneDataRD scene_data;
	scene_data.cam_projection = p_cam_projection;
	scene_data.cam_transform = p_cam_transform;
	scene_data.view_projection[0] = p_cam_projection;
	scene_data.emissive_exposure_normalization = p_exposure_normalization;
	scene_data.time = time;
	scene_data.time_step = time_step;
	scene_data.main_cam_transform = p_cam_transform;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.instances = &p_instances;

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_framebuffer);
	Size2i viewport_size = p_region.size == Size2i() ? screen_size : p_region.size;
	_setup_environment(&render_data, true, screen_size, viewport_size, Color());

	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, PASS_MODE_DEPTH_MATERIAL);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);

	RID rp_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default());
	RenderListParameters params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), true, PASS_MODE_DEPTH_MATERIAL, rp_set, scene_shader.default_specialization);
	Vector<Color> clear = { Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0) };
	RD::DrawListID dl = RD::get_singleton()->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_ALL, clear, 0.0f, 0, p_region);
	_render_list(dl, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &params, 0, params.element_count);
	RD::get_singleton()->draw_list_end();
}

void RenderAngeUnified::_render_uv2(const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) {
	_ensure_3d_resources();
	_update_render_base_uniform_set();

	RenderSceneDataRD scene_data;
	scene_data.material_uv2_mode = true;
	scene_data.emissive_exposure_normalization = -1.0f;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.instances = &p_instances;

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_framebuffer);
	Size2i viewport_size = p_region.size == Size2i() ? screen_size : p_region.size;
	_setup_environment(&render_data, true, screen_size, viewport_size, Color());

	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, PASS_MODE_DEPTH_MATERIAL);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);

	RID rp_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default());
	RenderListParameters params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), true, PASS_MODE_DEPTH_MATERIAL, rp_set, scene_shader.default_specialization, false);
	Vector<Color> clear = { Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0) };
	RD::DrawListID dl = RD::get_singleton()->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_ALL, clear, 0.0f, 0, p_region);

	static const Vector2 uv_offsets[9] = {
		Vector2(-1, 1), Vector2(1, 1), Vector2(1, -1), Vector2(-1, -1),
		Vector2(-1, 0), Vector2(1, 0), Vector2(0, -1), Vector2(0, 1), Vector2(0, 0)
	};
	for (int i = 0; i < 9; i++) {
		params.uv_offset = Vector2(uv_offsets[i].x / MAX(1, p_region.size.width), uv_offsets[i].y / MAX(1, p_region.size.height));
		_render_list(dl, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &params, 0, params.element_count);
	}
	params.uv_offset = Vector2();
	_render_list(dl, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &params, 0, params.element_count);
	RD::get_singleton()->draw_list_end();
}

void RenderAngeUnified::_render_sdfgi(Ref<RenderSceneBuffersRD> p_render_buffers, const Vector3i &p_from, const Vector3i &p_size, const AABB &p_bounds, const PagedArray<RenderGeometryInstance *> &p_instances, const RID &p_albedo_texture, const RID &p_emission_texture, const RID &p_emission_aniso_texture, const RID &p_geom_facing_texture, float p_exposure_normalization) {
}

void RenderAngeUnified::_render_particle_collider_heightfield(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances) {
	_ensure_3d_resources();
	_update_render_base_uniform_set();

	RenderSceneDataRD scene_data;
	scene_data.flip_y = true;
	scene_data.cam_projection = p_cam_projection;
	scene_data.cam_transform = p_cam_transform;
	scene_data.view_projection[0] = p_cam_projection;
	scene_data.z_far = p_cam_projection.get_z_far();
	scene_data.time = time;
	scene_data.time_step = time_step;
	scene_data.main_cam_transform = p_cam_transform;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.instances = &p_instances;

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_fb);
	_setup_environment(&render_data, true, screen_size, screen_size, Color(), false, false);

	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, PASS_MODE_SHADOW);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);

	RID rp_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default());
	RenderListParameters params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), false, PASS_MODE_SHADOW, rp_set, scene_shader.default_specialization);
	_render_list_with_draw_list(&params, p_fb);
}

Error RenderAngeUnified::_render_particle_collider_heightfield_checked(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances, RendererRD::HeightCaptureCheckedSink &r_sink) {
	return r_sink.reject(ERR_UNAVAILABLE);
}

void RenderAngeUnified::_setup_environment(const RenderDataRD *p_render_data, bool p_no_fog, const Size2i &p_screen_size, const Size2 &p_viewport_size, const Color &p_default_bg_color, bool p_opaque_render_buffers, bool p_pancake_shadows, RID p_radiance, bool p_capture_ubo_cache) {
	RID env = is_environment(p_render_data->environment) ? p_render_data->environment : RID();
	RID ref_probe = p_render_data->reflection_probe.is_valid() ? RendererRD::LightStorage::get_singleton()->reflection_probe_instance_get_probe(p_render_data->reflection_probe) : RID();

	if (scene_state.uniform_buffers.get_size(0u) == 0u) {
		scene_state.uniform_buffers.set_uniform_size(0u, p_render_data->scene_data->get_uniform_buffer_size_bytes());
	}

	float lum_mult = p_render_data->render_buffers.is_valid() ? p_render_data->render_buffers->get_luminance_multiplier() : 1.0f;
	scene_state.uniform_buffers.prepare_for_upload();
	float scale_sq = 1.0f;
	if (p_render_data->render_buffers.is_valid()) {
		const Size2i in_sz = p_render_data->render_buffers->get_effective_internal_size();
		const Size2i out_sz = p_render_data->render_buffers->get_target_size();
		if (in_sz.x > 0 && out_sz.x > 0 && in_sz.x < out_sz.x) {
			const float ratio = float(in_sz.x) / float(out_sz.x);
			scale_sq = CLAMP(ratio * ratio, 0.1f, 1.0f);
		}
	}
	p_render_data->scene_data->roughness_limiter_scale = scale_sq;
	RID target_ubo = scene_state.uniform_buffers.get_for_upload(0u);
	LocalVector<uint8_t> *ubo_cache = p_capture_ubo_cache ? &scene_state.last_main_ubo_bytes : nullptr;
	p_render_data->scene_data->update_ubo(target_ubo, get_debug_draw_mode(), env, ref_probe, p_render_data->camera_attributes, p_pancake_shadows, p_screen_size, p_viewport_size, p_default_bg_color, lum_mult, p_opaque_render_buffers, false, p_opaque_render_buffers && !p_no_fog ? p_render_data->render_buffers.ptr() : nullptr, p_radiance, nullptr, ubo_cache);
	if (p_capture_ubo_cache) {
		scene_state.last_main_ubo_rid = target_ubo;
	}
}

RID RenderAngeUnified::_setup_half_res_scene_ubo(const RenderDataRD *p_render_data, const Size2i &p_half_size) {
	if (scene_state.half_res_uniform_buffers.get_size(0u) == 0u) {
		scene_state.half_res_uniform_buffers.set_uniform_size(0u, p_render_data->scene_data->get_uniform_buffer_size_bytes());
	}
	scene_state.half_res_uniform_buffers.prepare_for_upload();
	RID half_ubo = scene_state.half_res_uniform_buffers.get_for_upload(0u);

	const RID main_ubo = scene_state.uniform_buffers._get_if_ready(0u);
	DEV_ASSERT(main_ubo.is_valid() && main_ubo == scene_state.last_main_ubo_rid && !scene_state.last_main_ubo_bytes.is_empty());
	if (likely(main_ubo.is_valid() && main_ubo == scene_state.last_main_ubo_rid && !scene_state.last_main_ubo_bytes.is_empty())) {
		if (likely(RenderSceneDataRD::upload_resized_ubo_from_cache(half_ubo, scene_state.last_main_ubo_bytes, p_half_size, p_half_size) == OK)) {
			return half_ubo;
		}
	}
	return main_ubo;
}

void RenderAngeUnified::enable_features(BitField<FeatureBits> p_feature_bits) {
	if (p_feature_bits.has_flag(FEATURE_FP32_BIT)) {
		scene_shader.enable_fp32_shader_group();
	}
	if (p_feature_bits.has_flag(FEATURE_FP16_BIT)) {
		scene_shader.enable_fp16_shader_group();
	}
	if (p_feature_bits.has_flag(FEATURE_MULTIVIEW_BIT)) {
		scene_shader.enable_multiview_shader_group();
	}
	if (p_feature_bits.has_flag(FEATURE_VRS_BIT) && is_dynamic_gi_supported()) {
		gi.enable_vrs_shader_group();
	}
}

String RenderAngeUnified::get_name() const {
	return "ange_unified";
}

bool RenderAngeUnified::free(RID p_rid) {
	return RendererSceneRenderRD::free(p_rid);
}

void RenderAngeUnified::update() {
	RendererSceneRenderRD::update();
	scene_state.shrink_idle_uma_buffers();
	if (world_voxels.is_allocated()) {
		const uint64_t cur_frame = RSG::rasterizer ? RSG::rasterizer->get_frame_number() : 0u;
		if (world_voxels_touched_frame != cur_frame &&
				(world_voxels_touched_frame == UINT64_MAX || cur_frame > world_voxels_touched_frame + 1u)) {
			world_voxels.mark_unused_frame();
		}
	}
	_update_global_pipeline_data_requirements_from_project();
	_update_global_pipeline_data_requirements_from_light_storage();
}

bool RenderAngeUnified::is_dynamic_gi_supported() const {
	// ange_unified implements its own RealtimeHybridGI + WorldVoxelGI and does not
	// use Godot's legacy RendererRD::GI (VoxelGI/SDFGI). Returning false avoids
	// eagerly compiling all VoxelGI/SDFGI shaders during startup; sdfgi_update_data
	// used by WorldVoxelGI / WaterRtReflections is populated independently by RendererSceneCull.
	return false;
}

bool RenderAngeUnified::is_volumetric_supported() const {
	return false;
}

uint32_t RenderAngeUnified::get_max_elements() const {
	return ANGE_ZBIN_MAX_LIGHTS;
}

RenderAngeUnified *RenderAngeUnified::singleton = nullptr;

void RenderAngeUnified::_update_shader_quality_settings() {
	SceneShaderAngeUnified::ShaderSpecialization specialization = {};
	specialization.soft_shadow_samples = soft_shadow_samples_get();
	specialization.penumbra_shadow_samples = penumbra_shadow_samples_get();
	specialization.directional_soft_shadow_samples = directional_soft_shadow_samples_get();
	specialization.directional_penumbra_shadow_samples = directional_penumbra_shadow_samples_get();
	specialization.decal_use_mipmaps =
			decals_get_filter() == RSE::DECAL_FILTER_NEAREST_MIPMAPS ||
			decals_get_filter() == RSE::DECAL_FILTER_LINEAR_MIPMAPS ||
			decals_get_filter() == RSE::DECAL_FILTER_NEAREST_MIPMAPS_ANISOTROPIC ||
			decals_get_filter() == RSE::DECAL_FILTER_LINEAR_MIPMAPS_ANISOTROPIC;
	specialization.projector_use_mipmaps =
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS_ANISOTROPIC ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS_ANISOTROPIC;
	specialization.use_lightmap_bicubic_filter = lightmap_filter_bicubic_get();
	specialization.use_material_debanding = material_use_debanding_get();
	specialization.luminance_multiplier = 1.0f;
	scene_shader.set_default_specialization(specialization);

	tile_pipeline_tasks.clear_pipelines();
	tile_lighting_pipelines.clear();

	base_uniforms_changed();
}

RenderAngeUnified::RenderAngeUnified() {
	singleton = this;

	// Unified scene shaders are too large when UBERSHADER keeps all specialization
	// branches live (causing MTLCompilerService crashes/XPC retries on iOS/macOS
	// Metal and compile failures on mobile GPUs). Always use specialized pipelines.
	disable_ubershaders = true;
	// Metal lowers Vulkan subpass input attachments to colorAttachments[1..N] in the same
	// MTLRenderPassDescriptor, and Metal validation forbids dual-source blending with MRT.
	use_dual_src_tile_fog = RD::get_singleton()->has_feature(RD::SUPPORTS_DUAL_SRC_BLEND) &&
			RD::get_singleton()->get_device_api_name() != "Metal";

	RendererRD::LightStorage::get_singleton()->directional_shadow_atlas_set_size(MAX(int(GLOBAL_GET("rendering/lights_and_shadows/directional_shadow/size")), 2048), false);

	sky.set_texture_format(_render_buffers_get_preferred_color_format());

	String defines;
	defines += "\n#define MAX_ROUGHNESS_LOD " + itos(get_roughness_layers() - 1) + ".0\n";
	if (is_using_radiance_octmap_array()) {
		defines += "\n#define USE_RADIANCE_OCTMAP_ARRAY\n";
	}
	defines += "\n#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS " + itos(MAX_DIRECTIONAL_LIGHTS) + "\n";

	bool force_vertex_shading = GLOBAL_GET("rendering/shading/overrides/force_vertex_shading");
	if (force_vertex_shading) {
		defines += "\n#define USE_VERTEX_LIGHTING\n";
	}
	bool specular_occlusion = GLOBAL_GET("rendering/reflections/specular_occlusion/enabled");
	if (!specular_occlusion) {
		defines += "\n#define SPECULAR_OCCLUSION_DISABLED\n";
	}

	scene_state.max_lightmaps = MAX_LIGHTMAPS;
	defines += "\n#define MAX_LIGHTMAP_TEXTURES " + itos(scene_state.max_lightmaps) + "\n";
	defines += "\n#define MAX_LIGHTMAPS " + itos(scene_state.max_lightmaps) + "\n";
	scene_state.lightmap_buffer = RD::get_singleton()->storage_buffer_create(sizeof(LightmapData) * scene_state.max_lightmaps);

	scene_state.max_lightmap_captures = 2048;
	scene_state.lightmap_captures = memnew_arr(LightmapCaptureData, scene_state.max_lightmap_captures);
	scene_state.lightmap_capture_buffer = RD::get_singleton()->storage_buffer_create(sizeof(LightmapCaptureData) * scene_state.max_lightmap_captures);

	defines += "\n#define MATERIAL_UNIFORM_SET " + itos(MATERIAL_UNIFORM_SET) + "\n";
#ifdef REAL_T_IS_DOUBLE
	defines += "\n#define USE_DOUBLE_PRECISION\n";
#endif
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	if (bool(GLOBAL_GET("rendering/textures/streaming/enabled"))) {
		defines += "\n#define TEXTURE_STREAMING\n";
	}
#endif

	// The full depth interval forces the original PCSS path until the map is ready.
	RD::TextureFormat neutral_bounds;
	neutral_bounds.format = RD::DATA_FORMAT_R8G8_UNORM;
	neutral_bounds.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
	shadow_tiles.fallback = RD::get_singleton()->texture_create(neutral_bounds, RD::TextureView(), { Vector<uint8_t>{ 0, 255 } });

	// Defer heavy 3D LUT bakes, Z-bin buffers, default 3D material compilation,
	// and TileLightingPassShaderRD initialization until the first 3D scene/geometry use.
	hybrid_gi.initialize();
	driver_quirks.detect(RD::get_singleton());
	world_voxels.initialize(is_using_radiance_octmap_array());

	Vector<uint8_t> ubo_zero;
	ubo_zero.resize(sizeof(AngeUnifiedParamsUBO));
	memset(ubo_zero.ptrw(), 0, ubo_zero.size());
	unified_params_ubo = RD::get_singleton()->uniform_buffer_create(sizeof(AngeUnifiedParamsUBO), ubo_zero);

	if (use_dual_src_tile_fog) {
		defines += "\n#define ANGE_DUAL_SRC_TILE_FOG\n";
	}
	scene_shader.init(defines, disable_ubershaders);

	tile_lighting_base_defines = defines;
	{
		RD *tile_rd = RD::get_singleton();
		constexpr uint32_t subgroup_ops = RD::SUBGROUP_BASIC_BIT | RD::SUBGROUP_ARITHMETIC_BIT | RD::SUBGROUP_BALLOT_BIT;
		if ((tile_rd->limit_get(RD::LIMIT_SUBGROUP_IN_SHADERS) & RD::SHADER_STAGE_FRAGMENT_BIT) != 0 &&
				(tile_rd->limit_get(RD::LIMIT_SUBGROUP_OPERATIONS) & subgroup_ops) == subgroup_ops) {
			tile_lighting_base_defines += "\n#define USE_SUBGROUP_OPS\n";
		}
	}

	tile_pipeline_tasks.set_creation_object_and_function(this, &RenderAngeUnified::_compile_tile_pipeline);
	_update_shader_quality_settings();
	_update_global_pipeline_data_requirements_from_project();
}

void RenderAngeUnified::_ensure_3d_resources() {
	if (resources_3d_initialized) {
		return;
	}
	scene_shader.ensure_default_material();
	kulla_conty_lut.initialize();

	// Encode the fourth root so even the last transmission sample is a normal half.
	Vector<uint8_t> water_bytes;
	water_bytes.resize(WaterAbsorption::width * 2 * sizeof(uint16_t));
	auto *samples = reinterpret_cast<uint16_t *>(water_bytes.ptrw());
	for (int i = 0; i < WaterAbsorption::width; ++i) {
		auto pair = WaterAbsorption::sample(i);
		samples[2 * i] = Math::make_half_float(pair[0]);
		samples[2 * i + 1] = Math::make_half_float(pair[1]);
	}
	RD::TextureFormat water_format;
	water_format.width = WaterAbsorption::width;
	water_format.format = RD::DATA_FORMAT_R16G16_SFLOAT;
	water_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
	water_absorption_lut = RD::get_singleton()->texture_create(water_format, RD::TextureView(), { water_bytes });
	water_textures.initialize();
	zbin_light_grid.initialize();
	resources_3d_initialized = true;
}

void RenderAngeUnified::_ensure_tile_lighting_shader() {
	if (tile_lighting_version.is_valid()) {
		return;
	}
	if (!tile_lighting_shader_initialized) {
		Vector<ShaderRD::VariantDefine> tile_variants;
		tile_variants.resize(TILE_SHADER_VARIANT_MAX);
		String fp16_def = scene_shader.use_fp16 ? "\n#define EXPLICIT_FP16\n" : "";
		for (uint32_t v = 0; v < TILE_SHADER_BASE_FIRST; v++) {
			String vdef = fp16_def;
			if (v & TILE_SHADER_COMPACT_NORMAL) {
				vdef += "\n#define EXPORT_NORMAL_ROUGHNESS\n";
			}
			if (v & TILE_SHADER_AREA_LIGHTS) {
				vdef += "\n#define TILE_AREA_LIGHTS\n";
			}
			if (v & TILE_SHADER_NATIVE_FOG) {
				vdef += "\n#define TILE_NATIVE_FOG\n";
			}
			if (v & TILE_SHADER_WORLD_REFLECTIONS) {
				vdef += "\n#define TILE_WORLD_REFLECTIONS_ENABLED\n";
			}
			if (v & TILE_SHADER_EXTENDED_SHADING) {
				vdef += "\n#define TILE_EXTENDED_SHADING\n";
			}
			if (v & TILE_SHADER_MULTIVIEW) {
				vdef += "\n#define USE_MULTIVIEW\n";
			}
			tile_variants.write[v] = ShaderRD::VariantDefine(int(v), vdef, false);
			if ((v & (TILE_SHADER_MULTIVIEW | TILE_SHADER_AREA_LIGHTS)) == 0) {
				// Used by TILE_SPLIT_MALI_COARSE (1 draw for Indirect+Dir+SharpRefl with Local & Fog stripped):
				// keep sharp world reflections inline so Mali avoids an extra fullscreen pass without dropping glossy lobes.
				const uint32_t base = _tile_base_variant(v);
				String base_def = vdef + "\n#define TILE_PASS_BASE\n";
				tile_variants.write[base] = ShaderRD::VariantDefine(int(base), base_def, false);
			}
			if ((v & ~(TILE_SHADER_NATIVE_FOG | TILE_SHADER_EXTENDED_SHADING)) == 0) {
				const uint32_t sharp = _tile_sharp_variant(v, false);
				const uint32_t sharp_mrt = _tile_sharp_variant(v, true);
				const String sharp_def = vdef + "\n#define TILE_WORLD_REFLECTIONS_ENABLED\n#define TILE_PASS_SHARP_REFL\n";
				tile_variants.write[sharp] = ShaderRD::VariantDefine(int(sharp), sharp_def, false);
				tile_variants.write[sharp_mrt] = ShaderRD::VariantDefine(int(sharp_mrt), sharp_def + "#define TILE_LOCAL_MRT\n", false);
			}
			if ((v & ~(TILE_SHADER_AREA_LIGHTS | TILE_SHADER_EXTENDED_SHADING)) == 0) {
				// RD validates the shader output mask before applying the attachment write masks.
				// Keep the four local permutations lazy for each framebuffer layout.
				const uint32_t local = _tile_local_variant(v, false);
				const uint32_t local_mrt = _tile_local_variant(v, true);
				vdef += "\n#define TILE_PASS_LOCAL\n";
				tile_variants.write[local] = ShaderRD::VariantDefine(int(local), vdef, false);
				tile_variants.write[local_mrt] = ShaderRD::VariantDefine(int(local_mrt), vdef + "\n#define TILE_LOCAL_MRT\n", false);
			}
		}

		Vector<RD::PipelineImmutableSampler> imm;
		RD::PipelineImmutableSampler imm_sh;
		imm_sh.binding = 2;
		imm_sh.append_id(scene_shader.shadow_sampler);
		imm_sh.uniform_type = RenderingDeviceCommons::UNIFORM_TYPE_SAMPLER;
		imm.push_back(imm_sh);

		Vector<uint64_t> dyn_bufs;
		dyn_bufs.push_back(ShaderRD::DynamicBuffer::encode(RENDER_PASS_UNIFORM_SET, 0));
		dyn_bufs.push_back(ShaderRD::DynamicBuffer::encode(RENDER_PASS_UNIFORM_SET, 1));
		for (uint32_t v = 0; v < 6; ++v) {
			const String extended = (v & 1u) ? "#define TILE_EXTENDED_SHADING\n" : "";
			String reflection;
			if (v >= 4u) {
				reflection = "#define TILE_WORLD_REFLECTIONS_ENABLED\n";
			} else if (v >= 2u) {
				reflection = "#define TILE_WORLD_REFLECTIONS_ENABLED\n#define TILE_DEFER_SHARP_WORLD_REFL\n";
			}
			const String indirect_def = fp16_def + "\n#define TILE_PASS_BASE\n#define TILE_PASS_INDIRECT\n" + extended + reflection;
			tile_variants.write[TILE_SHADER_INDIRECT_FIRST + v] = ShaderRD::VariantDefine(int(TILE_SHADER_INDIRECT_FIRST + v), indirect_def, false);
			tile_variants.write[TILE_SHADER_INDIRECT_MRT_FIRST + v] = ShaderRD::VariantDefine(int(TILE_SHADER_INDIRECT_MRT_FIRST + v), indirect_def + "#define EXPORT_NORMAL_ROUGHNESS\n", false);
			if (v < 2u) {
				String dir_def = fp16_def + "\n#define TILE_PASS_BASE\n#define TILE_PASS_DIR\n" + extended;
				if (driver_quirks.prefer_single_directional_exit) {
					dir_def += "\n#define TILE_SINGLE_DIRECTIONAL_EXIT\n";
				}
				tile_variants.write[TILE_SHADER_DIR_FIRST + v] = ShaderRD::VariantDefine(int(TILE_SHADER_DIR_FIRST + v), dir_def, false);
				tile_variants.write[TILE_SHADER_DIR_MRT_FIRST + v] = ShaderRD::VariantDefine(int(TILE_SHADER_DIR_MRT_FIRST + v), dir_def + "#define TILE_LOCAL_MRT\n", false);
			}
		}
		tile_variants.write[TILE_SHADER_FOG] = ShaderRD::VariantDefine(int(TILE_SHADER_FOG), fp16_def + "\n#define TILE_NATIVE_FOG\n#define TILE_PASS_FOG\n", false);
		tile_variants.write[TILE_SHADER_FOG_COMPOSE] = ShaderRD::VariantDefine(int(TILE_SHADER_FOG_COMPOSE), fp16_def + "\n#define TILE_NATIVE_FOG\n#define TILE_PASS_FOG_COMPOSE\n", false);
		tile_variants.write[TILE_SHADER_FOG_WATER_COMPOSE] = ShaderRD::VariantDefine(int(TILE_SHADER_FOG_WATER_COMPOSE), fp16_def + "\n#define TILE_NATIVE_FOG\n#define TILE_PASS_FOG_COMPOSE\n#define TILE_PASS_CAMERA_WATER\n", false);
		tile_lighting_shader.initialize(tile_variants, tile_lighting_base_defines, imm, dyn_bufs);
		tile_lighting_shader_initialized = true;
	}
	tile_lighting_version = tile_lighting_shader.version_create();
}

RenderAngeUnified::~RenderAngeUnified() {
	if (RendererRD::LightStorage::get_singleton()) {
		RendererRD::LightStorage::get_singleton()->directional_shadow_atlas_set_size(0);
	}
	RD *rd = RD::get_singleton();

	tile_pipeline_tasks.clear_pipelines();
	tile_lighting_pipelines.clear();

	if (shadow_minmax.texture.is_valid()) {
		rd->free_rid(shadow_minmax.texture);
	}
	if (shadow_minmax.version.is_valid()) {
		if (shadow_minmax.pipeline.is_valid()) {
			rd->free_rid(shadow_minmax.pipeline);
		}
		shadow_minmax.shader.version_free(shadow_minmax.version);
	}
	for (RID rid : { shadow_tiles.raw, shadow_tiles.dilated, shadow_tiles.fallback, shadow_tiles.pipelines[0], shadow_tiles.pipelines[1] }) {
		if (rid.is_valid()) {
			rd->free_rid(rid);
		}
	}
	if (shadow_tiles.version.is_valid()) {
		shadow_tiles.shader.version_free(shadow_tiles.version);
	}

	if (sdsm_version.is_valid()) {
		rd->free_rid(sdsm_pipeline);
		sdsm_shader.version_free(sdsm_version);
	}

	if (tile_lighting_version.is_valid()) {
		tile_lighting_shader.version_free(tile_lighting_version);
		tile_lighting_version = RID();
	}

	if (unified_params_ubo.is_valid()) {
		rd->free_rid(unified_params_ubo);
		unified_params_ubo = RID();
	}

	world_voxels.free();
	water_rt.free();
	hybrid_gi.free();
	zbin_light_grid.free();
	if (water_absorption_lut.is_valid()) {
		RD::get_singleton()->free_rid(water_absorption_lut);
		water_absorption_lut = RID();
	}
	water_textures.free();
	kulla_conty_lut.free();

	if (ltc.lut1_texture.is_valid()) {
		RS::get_singleton()->free_rid(ltc.lut1_texture);
	}
	if (ltc.lut2_texture.is_valid()) {
		RS::get_singleton()->free_rid(ltc.lut2_texture);
	}
	warmed_external_pipelines.clear();
	if (native_qualification_zero_storage_buffer.is_valid()) {
		rd->free_rid(native_qualification_zero_storage_buffer);
	}
	if (native_qualification_zero_uniform_buffer.is_valid()) {
		rd->free_rid(native_qualification_zero_uniform_buffer);
	}

	scene_state.uniform_buffers.uninit();
	scene_state.half_res_uniform_buffers.uninit();
	for (uint32_t i = 0; i < RENDER_LIST_MAX; i++) {
		scene_state.instance_buffer[i].uninit();
	}
	if (scene_state.lightmap_buffer.is_valid()) {
		rd->free_rid(scene_state.lightmap_buffer);
	}
	if (scene_state.lightmap_capture_buffer.is_valid()) {
		rd->free_rid(scene_state.lightmap_capture_buffer);
	}
	memdelete_arr(scene_state.lightmap_captures);
}
