/**************************************************************************/
/*  render_ange_unified_geometry.cpp                                      */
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

#include "core/config/project_settings.h"
#include "core/profiling/qa_pipeline_interval.h"
#include "core/extension/gdextension_scene_late_depth.h"
#include "servers/rendering/renderer_rd/ange_unified/render_ange_unified.h"
#include "servers/rendering/renderer_rd/effects/separate_translucency.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_default.h"
#include "servers/rendering/storage/ltc_lut.gen.h"
#include "servers/rendering/storage/utilities.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep

#include <algorithm>
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
#include "modules/texture_streaming/texture_streaming.h"
#endif

#define PRELOAD_PIPELINES_ON_SURFACE_CACHE_CONSTRUCTION 1

using namespace RendererSceneRenderImplementation;

/* Instance Buffer & Render List */

void RenderAngeUnified::SceneState::grow_instance_buffer(RenderListType p_render_list, uint32_t p_req_element_count, bool p_append) {
	if (p_req_element_count > 0) {
		if (instance_buffer[p_render_list].get_size(0u) < p_req_element_count * sizeof(SceneState::InstanceData)) {
			instance_buffer[p_render_list].uninit();
			uint32_t new_size = Math::nearest_power_of_2_templated(MAX(uint64_t(instance_buffer_min_elements(p_render_list)), p_req_element_count));
			instance_buffer[p_render_list].set_storage_size(0u, new_size * sizeof(SceneState::InstanceData));
			curr_gpu_ptr[p_render_list] = nullptr;
		}
		if (instance_buffer[p_render_list].prepare_for_map(p_append)) {
			curr_gpu_ptr[p_render_list] = nullptr;
		}
	} else if (instance_buffer[p_render_list].shrink_if_idle()) {
		curr_gpu_ptr[p_render_list] = nullptr;
	}
}

void RenderAngeUnified::_fill_instance_data(RenderListType p_render_list, uint32_t p_offset, int32_t p_max_elements, bool p_update_buffer, bool p_gbuffer_only) {
	RenderList *rl = &render_list[p_render_list];
	uint32_t element_total = p_max_elements >= 0 ? uint32_t(p_max_elements) : rl->elements.size();
	rl->element_info.resize(p_offset + element_total);

	uint64_t frame = RSG::rasterizer->get_frame_number();
	scene_state.grow_instance_buffer(p_render_list, p_offset + element_total, p_offset != 0u);
	if (unlikely(element_total > 0u && scene_state.instance_buffer[p_render_list]._get_if_ready(0u).is_null())) {
		WARN_PRINT_ONCE("RenderAngeUnified: instance buffer allocation failed (OOM); skipping instance upload.");
		memset(rl->element_info.ptr() + p_offset, 0, sizeof(RenderElementInfo) * element_total);
		return;
	}
	if (!scene_state.curr_gpu_ptr[p_render_list] && element_total > 0u) {
		element_total += p_offset;
		p_offset = 0u;
		scene_state.curr_gpu_ptr[p_render_list] = reinterpret_cast<SceneState::InstanceData *>(scene_state.instance_buffer[p_render_list].map_raw_for_upload(0u));
	}

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	TextureStreaming *texture_streaming = TextureStreaming::get_singleton();
#endif
	SceneState::InstanceData *gpu_base = scene_state.curr_gpu_ptr[p_render_list];
	if (unlikely(!gpu_base && element_total > 0u)) {
		WARN_PRINT_ONCE("RenderAngeUnified: instance buffer allocation/map failed (OOM); skipping instance upload.");
		memset(rl->element_info.ptr() + p_offset, 0, sizeof(RenderElementInfo) * element_total);
		return;
	}
	for (uint32_t i = 0; i < element_total; i++) {
		GeometryInstanceSurfaceDataCache *surface = rl->elements[i + p_offset];
		GeometryInstanceAngeUnified *inst = surface->owner;

		SceneState::InstanceData &instance_data = gpu_base[i + p_offset];
		static constexpr float kIdentity3x4[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		if (inst->prev_transform_dirty && frame > inst->prev_transform_change_frame) {
			inst->prev_transform = inst->transform;
			memcpy(inst->prev_transform_3x4, inst->transform_3x4, sizeof(inst->prev_transform_3x4));
			inst->prev_transform_dirty = false;
		}

		if (inst->store_transform_cache) {
			memcpy(instance_data.transform, inst->transform_3x4, sizeof(inst->transform_3x4));
			memcpy(instance_data.prev_transform, inst->prev_transform_3x4, sizeof(inst->prev_transform_3x4));
#ifdef REAL_T_IS_DOUBLE
			RendererRD::MaterialStorage::split_double(inst->transform.origin.x, &instance_data.transform[3], &instance_data.model_precision[0]);
			RendererRD::MaterialStorage::split_double(inst->transform.origin.y, &instance_data.transform[7], &instance_data.model_precision[1]);
			RendererRD::MaterialStorage::split_double(inst->transform.origin.z, &instance_data.transform[11], &instance_data.model_precision[2]);
			RendererRD::MaterialStorage::split_double(inst->prev_transform.origin.x, &instance_data.prev_transform[3], &instance_data.prev_model_precision[0]);
			RendererRD::MaterialStorage::split_double(inst->prev_transform.origin.y, &instance_data.prev_transform[7], &instance_data.prev_model_precision[1]);
			RendererRD::MaterialStorage::split_double(inst->prev_transform.origin.z, &instance_data.prev_transform[11], &instance_data.prev_model_precision[2]);
#endif
		} else {
			memcpy(instance_data.transform, kIdentity3x4, sizeof(kIdentity3x4));
			memcpy(instance_data.prev_transform, kIdentity3x4, sizeof(kIdentity3x4));
#ifdef REAL_T_IS_DOUBLE
			memset(instance_data.model_precision, 0, sizeof(instance_data.model_precision));
			memset(instance_data.prev_model_precision, 0, sizeof(instance_data.prev_model_precision));
#endif
		}

		instance_data.flags = inst->flags_cache;
		instance_data.gi_offset = inst->gi_offset_cache;
		instance_data.layer_mask = inst->layer_mask;
		instance_data.instance_uniforms_ofs = uint32_t(inst->shader_uniforms_offset);
		instance_data.set_lightmap_uv_scale(inst->lightmap_uv_scale);

		RenderElementInfo &info = rl->element_info[p_offset + i];
		info.value = uint32_t(surface->sort.sort_key1 & 0x1FF);
		if (p_render_list != RENDER_LIST_SECONDARY) {
			fill_push_constant_instance_indices(&instance_data, surface, info, frame, p_gbuffer_only);
		} else {
			// PASS_MODE_COLOR_TRANSPARENT, like secondary passes, specializes
			// all three local light counts, decals and reflection probes to zero.
			instance_data.omni_lights[0] = 0xFFFFFFFFu;
			instance_data.omni_lights[1] = 0xFFFFFFFFu;
			instance_data.spot_lights[0] = 0xFFFFFFFFu;
			instance_data.spot_lights[1] = 0xFFFFFFFFu;
			instance_data.area_lights[0] = 0xFFFFFFFFu;
			instance_data.area_lights[1] = 0xFFFFFFFFu;
			instance_data.decals[0] = 0xFFFFFFFFu;
			instance_data.decals[1] = 0xFFFFFFFFu;
			instance_data.reflection_probes[0] = 0xFFFFFFFFu;
			instance_data.reflection_probes[1] = 0xFFFFFFFFu;
		}

		uint32_t material_feedback_index = UINT32_MAX;
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		if (surface->material->material_feedback_rid.is_valid()) {
			material_feedback_index = texture_streaming->feedback_buffer_material_index(surface->material->material_feedback_rid);
		}
#endif
		instance_data.set_compressed_aabb(surface->compressed_aabb);
		instance_data.material_feedback_index = material_feedback_index;
		instance_data.set_uv_scale(surface->compressed_uv_scale);
		instance_data.material_reactive = surface->material ? surface->material->postfx_reactive : -1.0f;
		// Horizon 2 [B-091]: Forward adaptive per-emitter size scale via padding for external particles.
		uint32_t ext_size_bits = 0u;
		if (surface->external_surface_index != UINT32_MAX && inst->lod_bias > 0.0f && inst->lod_bias < 0.999f) {
			float size_scale = float(inst->lod_bias);
			memcpy(&ext_size_bits, &size_scale, sizeof(ext_size_bits));
		}
		instance_data.padding = ext_size_bits;
	}

	if (p_update_buffer && element_total > 0u) {
		RID inst_buf = scene_state.instance_buffer[p_render_list]._get_if_ready(0u);
		if (inst_buf.is_valid()) {
			RD::get_singleton()->buffer_flush(inst_buf);
		}
	}
}

_FORCE_INLINE_ static uint32_t _ange_indices_to_primitives(RSE::PrimitiveType p_primitive, uint32_t p_indices) {
	static const uint32_t divisor[RSE::PRIMITIVE_MAX] = { 1, 2, 1, 3, 1 };
	static const uint32_t subtractor[RSE::PRIMITIVE_MAX] = { 0, 0, 1, 0, 2 };
	return (p_indices - subtractor[p_primitive]) / divisor[p_primitive];
}

void RenderAngeUnified::RenderList::sort_gbuffer_solid_first() {
	const uint32_t p_size = elements.size();
	if (p_size <= 1u) {
		return;
	}
	sort_scratch.resize(p_size);
	GeometryInstanceSurfaceDataCache **elems = elements.ptr();
	SortKeyEntry *entries = sort_scratch.ptr();
	for (uint32_t i = 0u; i < p_size; i++) {
		GeometryInstanceSurfaceDataCache *s = elems[i];
		// Sort render_priority -> solid Early-ZS before Late-ZS cutouts -> full shader/material/geometry/lod batching
		// (avoids depth-bucketing cache thrash on TBDR GPUs that already perform hardware FPK, and keeps identical
		// (material, geometry, surface, uses_lightmap, lod_index) contiguous for hardware auto-instancing).
		const uint32_t late_zs = (s->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_LATE_ZS) ? 1u : 0u;
		const uint32_t bucket_key = (uint32_t(s->sort.priority) << 1u) | late_zs;
		const uint64_t key1 = (s->sort.sort_key1 & ~uint64_t(0xFFFFu)) |
				(uint64_t(s->sort.uses_lightmap) << 12u) |
				(uint64_t(s->sort.lod_index) << 4u) |
				uint64_t(s->sort.depth_layer);
		entries[i] = { bucket_key, s->sort.sort_key2, key1, s };
	}
	SortArray<SortKeyEntry, SortKeyEntryComparator> sorter;
	sorter.sort(entries, p_size);
	for (uint32_t i = 0u; i < p_size; i++) {
		elems[i] = entries[i].surf;
	}
}

void RenderAngeUnified::RenderList::sort_shadow_range(uint32_t p_from, uint32_t p_size) {
	if (p_size <= 1u) {
		return;
	}
	sort_scratch.resize(p_size);
	GeometryInstanceSurfaceDataCache **elems = elements.ptr() + p_from;
	SortKeyEntry *entries = sort_scratch.ptr();
	for (uint32_t i = 0u; i < p_size; i++) {
		GeometryInstanceSurfaceDataCache *s = elems[i];
		// Solid depth-only casters first (Early-Z occluders), grouped by shared-shadow + cull variant + primitive/multimesh
		// so PSO/material/vertex-array bindings stay hot and identical (geometry, surface, lod) coalesce into
		// hardware-instanced draws across depth layers; Late-ZS alpha cutouts last.
		const uint32_t late_zs = (s->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_LATE_ZS) ? 8u : 0u;
		const bool shared = (s->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL) != 0;
		const uint32_t shared_bit = shared ? 0u : 4u;
		const uint32_t cull_bits = (s->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) ? 2u : (s->owner->mirror ? 1u : 0u);
		const uint32_t bucket_key = late_zs | shared_bit | cull_bits;
		uint64_t key2;
		uint64_t key1;
		if (shared) {
			constexpr uint32_t kMultimeshMask = INSTANCE_DATA_FLAG_MULTIMESH | INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D | INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR | INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;
			key2 = (uint64_t(s->primitive) << 4u) | uint64_t((s->owner->flags_cache & kMultimeshMask) >> 12u);
			key1 = (uint64_t(s->sort.geometry_id) << 20u) | (uint64_t(s->sort.surface_index) << 12u) | (uint64_t(s->sort.lod_index) << 4u) | uint64_t(s->sort.depth_layer);
		} else {
			key2 = s->sort.sort_key2;
			key1 = (s->sort.sort_key1 & ~uint64_t(0xFFFFu)) |
					(uint64_t(s->sort.uses_lightmap) << 12u) |
					(uint64_t(s->sort.lod_index) << 4u) |
					uint64_t(s->sort.depth_layer);
		}
		entries[i] = { bucket_key, key2, key1, s };
	}
	SortArray<SortKeyEntry, SortKeyEntryComparator> sorter;
	sorter.sort(entries, p_size);
	for (uint32_t i = 0u; i < p_size; i++) {
		elems[i] = entries[i].surf;
	}
}

bool RenderAngeUnified::_is_moving_instance(const GeometryInstanceSurfaceDataCache *p_surface) {
	const auto *shader = p_surface->shader;
	return (p_surface->owner->flags_cache & INSTANCE_DATA_FLAGS_DYNAMIC) ||
			(shader && (shader->uses_camera_dependent_vertex() || (shader->uses_vertex_time && shader->uses_vertex)));
}

void RenderAngeUnified::_fill_render_list(RenderListType p_render_list, const RenderDataRD *p_render_data, PassMode p_pass_mode, bool p_append, bool p_defer_fog, LocalVector<GeometryInstanceSurfaceDataCache *> *p_generated_surfaces) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	active_render_data = p_render_data;

	if (p_render_list == RENDER_LIST_OPAQUE) {
		receiver_mask_count = 0;
		memset(tile_lighting_constants.receiver_masks, 0, sizeof(tile_lighting_constants.receiver_masks));
		scene_state.used_screen_texture = false;
		scene_state.used_depth_texture = false;
		scene_state.need_normal_roughness = false;
		scene_state.used_linear_hiz = false;
		scene_state.used_lake = false;
		scene_state.lake_cull_aabb = AABB();
		scene_state.lake_cull_safe = true;
		scene_state.used_lightmap = false;
		scene_state.used_opaque_stencil = false;
		scene_state.has_alpha_stencil = false;
		scene_state.has_sep_trans_stencil = false;
		scene_state.has_dynamic_opaque_motion = false;
		scene_state.has_moving_alpha_motion = false;
		scene_state.has_static_alpha_motion = false;
		scene_state.has_reactive_opaque = false;
		scene_state.has_depth_writing_custom_forward = false;
		scene_state.has_depth_writing_alpha = false;
		scene_state.has_custom_gbuffer_depth = false;
	}
	uint32_t lightmap_captures_used = 0;

	Plane near_plane(-p_render_data->scene_data->cam_transform.basis.get_column(Vector3::AXIS_Z), p_render_data->scene_data->cam_transform.origin);
	near_plane.d += p_render_data->scene_data->cam_projection.get_z_near();
	float z_max = MAX(1.0f, p_render_data->scene_data->cam_projection.get_z_far() - p_render_data->scene_data->cam_projection.get_z_near());

	if (p_pass_mode == PASS_MODE_GBUFFER && !p_append) {
		gbuffer_model_mask = 0;
		gbuffer_has_fractional_alpha = false;
	}
	RenderList *rl = &render_list[p_render_list];
	_update_dirty_geometry_instances();

	if (!p_append) {
		rl->clear();
		if (p_render_list == RENDER_LIST_OPAQUE) {
			render_list[RENDER_LIST_CUSTOM_FORWARD].clear();
			render_list[RENDER_LIST_ALPHA].clear();
			render_list[RENDER_LIST_ALPHA_AFTER_DOF].clear();
			scratch_skinned_instances.clear();
		}
	}

	const bool allow_adopted_replay = p_render_data->reflection_probe.is_null();
	const bool defer_late_transparent_replay = p_generated_surfaces && allow_adopted_replay &&
			(p_pass_mode == PASS_MODE_GBUFFER || p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT) &&
			GDExtensionDeviceExit::has_active_late_transparent_depth_phase(RD::get_singleton(), _resolve_scene_viewport(p_render_data));

	for (int i = 0; i < (int)p_render_data->instances->size(); i++) {
		GeometryInstanceAngeUnified *inst = static_cast<GeometryInstanceAngeUnified *>((*p_render_data->instances)[i]);

		Vector3 center = inst->transform.origin;
		if (p_render_data->scene_data->cam_orthogonal) {
			if (inst->use_aabb_center) {
				center = inst->transformed_aabb.get_support(-near_plane.normal);
			}
			inst->depth = near_plane.distance_to(center) - inst->sorting_offset;
		} else {
			if (inst->use_aabb_center) {
				center = inst->transformed_aabb.position + (inst->transformed_aabb.size * 0.5f);
			}
			inst->depth = p_render_data->scene_data->cam_transform.origin.distance_to(center) - inst->sorting_offset;
		}
		uint32_t depth_layer = CLAMP(int(inst->depth * 16.0f / z_max), 0, 15);

		uint32_t flags = inst->base_flags;
		if (inst->non_uniform_scale) {
			flags |= INSTANCE_DATA_FLAGS_NON_UNIFORM_SCALE;
		}
		if (inst->data->skeleton.is_valid()) {
			flags |= INSTANCE_DATA_FLAGS_DYNAMIC;
			if (p_render_list == RENDER_LIST_OPAQUE) {
				scratch_skinned_instances.push_back(inst);
			}
		}

		bool uses_lightmap = false;
		if (p_render_list == RENDER_LIST_OPAQUE) {
			if (inst->lightmap_instance.is_valid()) {
				int32_t lm_idx = -1;
				for (uint32_t j = 0; j < scene_state.lightmaps_used; j++) {
					if (scene_state.lightmap_ids[j] == inst->lightmap_instance) {
						lm_idx = j;
						break;
					}
				}
				if (lm_idx >= 0) {
					inst->gi_offset_cache = (inst->lightmap_slice_index << 16) | uint32_t(lm_idx);
					flags |= INSTANCE_DATA_FLAG_USE_LIGHTMAP;
					if (scene_state.lightmap_has_sh[lm_idx]) {
						flags |= INSTANCE_DATA_FLAG_USE_SH_LIGHTMAP;
					}
					uses_lightmap = true;
				} else {
					inst->gi_offset_cache = 0xFFFFFFFFu;
				}
			} else if (inst->lightmap_sh && lightmap_captures_used < scene_state.max_lightmap_captures) {
				const Color *src_cap = inst->lightmap_sh->sh;
				LightmapCaptureData &lcd = scene_state.lightmap_captures[lightmap_captures_used];
				for (int j = 0; j < 9; j++) {
					lcd.sh[j * 4 + 0] = src_cap[j].r;
					lcd.sh[j * 4 + 1] = src_cap[j].g;
					lcd.sh[j * 4 + 2] = src_cap[j].b;
					lcd.sh[j * 4 + 3] = src_cap[j].a;
				}
				flags |= INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE;
				inst->gi_offset_cache = lightmap_captures_used++;
				uses_lightmap = true;
			}

			bool transform_changed = inst->prev_transform_dirty;
			bool has_mesh_instance = inst->mesh_instance.is_valid();
			bool uses_particles = (inst->base_flags & INSTANCE_DATA_FLAG_PARTICLES) != 0;
			bool is_multimesh_with_motion = !uses_particles && (inst->base_flags & INSTANCE_DATA_FLAG_MULTIMESH) && mesh_storage->_multimesh_uses_motion_vectors_offsets(inst->data->base);
			if (transform_changed || has_mesh_instance || uses_particles || is_multimesh_with_motion) {
				flags |= INSTANCE_DATA_FLAGS_DYNAMIC;
			}
		}
		inst->flags_cache = flags;

		float lod_distance = p_render_data->scene_data->cam_orthogonal ? 1.0f : -1.0f;

		bool receiver_slot_assigned = false;
		GeometryInstanceSurfaceDataCache *surf = inst->surface_caches;
		if (p_generated_surfaces && !surf && inst->data->base_type == RSE::INSTANCE_PARTICLES) {
			surf = _collect_generated_slot_surfaces(inst, *p_render_data, *p_generated_surfaces, allow_adopted_replay, defer_late_transparent_replay);
		}
		while (surf) {
			if (!RenderDataRD::admission_succeeded(p_render_data->admit_surface_status(surf->material_generation))) {
				surf = surf->next;
				continue;
			}
			surf->sort.uses_lightmap = 0;

			if (p_render_data->scene_data->screen_mesh_lod_threshold > 0.0f && mesh_storage->mesh_surface_has_lod(surf->surface)) {
				if (lod_distance < 0.0f) {
					Vector3 aabb_min = inst->transformed_aabb.position;
					Vector3 aabb_max = inst->transformed_aabb.position + inst->transformed_aabb.size;
					Vector3 cam_pos = p_render_data->scene_data->main_cam_transform.origin;
					lod_distance = Vector3(0, 0, 0).max(aabb_min - cam_pos).max(cam_pos - aabb_max).length();
				}
				uint32_t indices = 0;
				surf->sort.lod_index = mesh_storage->mesh_surface_get_lod(surf->surface, inst->lod_model_scale * inst->lod_bias, lod_distance * p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, indices);
				if (p_render_data->render_info) {
					indices = _ange_indices_to_primitives(surf->primitive, indices);
					if (p_render_list == RENDER_LIST_OPAQUE) {
						p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += indices;
					} else if (p_render_list == RENDER_LIST_SECONDARY) {
						p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_SHADOW][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += indices;
					}
				}
			} else {
				surf->sort.lod_index = 0;
				if (p_render_data->render_info) {
					uint32_t to_draw = _ange_indices_to_primitives(surf->primitive, mesh_storage->mesh_surface_get_vertices_drawn_count(surf->surface)) * inst->instance_count;
					if (p_render_list == RENDER_LIST_OPAQUE) {
						p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += to_draw;
					} else if (p_render_list == RENDER_LIST_SECONDARY) {
						p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_SHADOW][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += to_draw;
					}
				}
			}

			if (p_pass_mode == PASS_MODE_GBUFFER || p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT || p_pass_mode == PASS_MODE_MOTION_VECTORS) {
#ifdef DEBUG_ENABLED
				bool force_alpha = unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW);
#else
				bool force_alpha = false;
#endif
				const bool uses_stencil = surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_STENCIL;
				const uint8_t postfx_stage = surf->material ? surf->material->postfx_translucency_stage : 0;
				const bool explicit_after_dof = !force_alpha && p_render_data->reflection_probe.is_null() &&
						postfx_stage == 2 &&
						!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE) &&
						surf->shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_MUL &&
						surf->shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_SUB;
				if ((explicit_after_dof || force_alpha || (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) &&
						surf->material && surf->material->postfx_motion_vectors) {
					if (_is_moving_instance(surf)) {
						scene_state.has_moving_alpha_motion = true;
					} else {
						scene_state.has_static_alpha_motion = true;
					}
				}
				if (explicit_after_dof) {
					scene_state.has_sep_trans_stencil |= uses_stencil;
					render_list[RENDER_LIST_ALPHA_AFTER_DOF].add_element(surf);
				} else {
					if (!force_alpha && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
						scene_state.used_opaque_stencil |= uses_stencil;
						// Geometry with custom depth/position or per-material fog writes its eligibility in Forward.
						bool use_forward = (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_CUSTOM_FORWARD) || uses_lightmap || (p_defer_fog && surf->shader->uses_inline_fog);
						if (p_pass_mode == PASS_MODE_GBUFFER && !use_forward) {
							if (!receiver_slot_assigned) {
								// Two flag bits select the complete mask. Forward-only surfaces need no slot.
								uint32_t slot = 0;
								while (slot < receiver_mask_count && tile_lighting_constants.receiver_masks[slot] != inst->layer_mask) {
									++slot;
								}
								if (slot == receiver_mask_count && slot < MAX_TILE_RECEIVER_MASKS) {
									tile_lighting_constants.receiver_masks[receiver_mask_count++] = inst->layer_mask;
								}
								inst->receiver_mask_slot = slot;
								receiver_slot_assigned = true;
							}
							use_forward = inst->receiver_mask_slot >= MAX_TILE_RECEIVER_MASKS;
						}
						if (p_pass_mode == PASS_MODE_GBUFFER && use_forward) {
							render_list[RENDER_LIST_CUSTOM_FORWARD].add_element(surf);
							scene_state.has_depth_writing_custom_forward |= surf->shader->writes_color_depth();
						} else {
							rl->add_element(surf);
							if (p_pass_mode == PASS_MODE_GBUFFER) {
								scene_state.has_custom_gbuffer_depth |= surf->shader->writes_depth;
								// Alpha-to-coverage without clipping or an AA edge can store material alpha.
								gbuffer_has_fractional_alpha |= surf->shader->uses_alpha && !surf->shader->uses_alpha_clip && !surf->shader->uses_alpha_antialiasing;
								if (!surf->shader->unshaded) {
									gbuffer_model_mask |= surf->shader->gbuffer_model_mask;
								}
							}
						}
						if (_is_moving_instance(surf)) {
							scene_state.has_dynamic_opaque_motion = true;
						}
						if (surf->material && surf->material->postfx_reactive > 0.0f) {
							scene_state.has_reactive_opaque = true;
						}
					}
					if (force_alpha || (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) {
						// Keep external particles in RENDER_LIST_ALPHA so they never enter
						// AAA Separate Translucency unless explicitly tagged postfx_stage == 2.
						const bool is_particle = (inst->base_flags & INSTANCE_DATA_FLAG_PARTICLES) != 0 && surf->external_surface_index == UINT32_MAX;
						const bool can_after_dof = !surf->shader->writes_color_depth() &&
								!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE) &&
								surf->shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_MUL &&
								surf->shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_SUB;
						const bool is_aaa = p_render_data->render_buffers.is_valid() && p_render_data->render_buffers->get_postfx().profile == ViewportPostFX::AAA;
						const bool after_dof = !force_alpha && p_render_data->reflection_probe.is_null() && can_after_dof &&
								(postfx_stage == 0 && is_aaa && is_particle);
						if (after_dof) {
							scene_state.has_sep_trans_stencil |= uses_stencil;
							render_list[RENDER_LIST_ALPHA_AFTER_DOF].add_element(surf);
						} else {
							scene_state.has_alpha_stencil |= uses_stencil;
							render_list[RENDER_LIST_ALPHA].add_element(surf);
							scene_state.has_depth_writing_alpha |= surf->shader->writes_color_depth();
						}
					}
					if (surf->shader->requires_unculled_lake || (surf->shader->uses_lake && inst->data->base_type != RSE::INSTANCE_MESH)) {
						scene_state.lake_cull_safe = false;
					}
				}

				if (uses_lightmap) {
					surf->sort.uses_lightmap = 1;
					scene_state.used_lightmap = true;
				}
				scene_state.need_normal_roughness |= bool(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_NORMAL_TEXTURE);
				if (surf->flags & (GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE | GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE)) {
					bool uses_screen_tex = (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE) != 0;
					bool uses_depth_tex = (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE) != 0;
					if (inst->instance_count == 0 && surf->external_surface.get_profile() != RendererRD::ExternalOutputConfig::INDEXED_144) {
						uses_screen_tex = false;
						uses_depth_tex = false;
					} else if (surf->external_surface_index != UINT32_MAX && !surf->external_surface.is_empty() &&
							inst->data && inst->data->base_type == RSE::INSTANCE_PARTICLES) {
						if (RendererRD::ParticlesStorage *ps = RendererRD::ParticlesStorage::get_singleton()) {
							bool ext_screen_tex = false;
							bool ext_depth_tex = false;
							ps->particles_external_query_owner_framebuffer_reads(inst->data->base, ext_screen_tex, ext_depth_tex);
							uses_screen_tex &= ext_screen_tex;
							uses_depth_tex &= ext_depth_tex;
						}
					}
					if (uses_screen_tex) {
						scene_state.used_screen_texture = true;
					}
					if (uses_depth_tex) {
						scene_state.used_depth_texture = true;
						scene_state.used_linear_hiz |= (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_LINEAR_HIZ) != 0;
						if (surf->shader->uses_lake && inst->data->base_type == RSE::INSTANCE_MESH) {
							if (scene_state.used_lake) {
								scene_state.lake_cull_aabb.merge_with(inst->transformed_aabb);
							} else {
								scene_state.lake_cull_aabb = inst->transformed_aabb;
							}
							scene_state.used_lake = true;
							scene_state.lake_bounds = inst->transform.xform(mesh_storage->mesh_get_aabb(inst->data->base));
						}
					}
				}
			} else if (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SHADOW_DP) {
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW) {
					rl->add_element(surf);
				}
			} else if (p_pass_mode == PASS_MODE_RSM || p_pass_mode == PASS_MODE_VOXEL) {
				if (surf->external_surface_index == UINT32_MAX && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE) && (!surf->shader->unshaded || p_pass_mode == PASS_MODE_VOXEL)) {
					rl->add_element(surf);
				}
			} else if (p_pass_mode == PASS_MODE_DEPTH_MATERIAL) {
				if (surf->external_surface_index == UINT32_MAX && (surf->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE | GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA))) {
					rl->add_element(surf);
				}
			}

			surf->sort.depth_layer = depth_layer;
			surf = surf->next;
		}
	}

	if (p_render_list == RENDER_LIST_OPAQUE && lightmap_captures_used > 0) {
		RD::get_singleton()->buffer_update(scene_state.lightmap_capture_buffer, 0, sizeof(LightmapCaptureData) * lightmap_captures_used, scene_state.lightmap_captures);
	}
}

void RenderAngeUnified::_render_list(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element) {
	switch (p_params->pass_mode) {
		case PASS_MODE_GBUFFER:
			_render_list_template<PASS_MODE_GBUFFER>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_COLOR:
			_render_list_template<PASS_MODE_COLOR>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_COLOR_TRANSPARENT:
			_render_list_template<PASS_MODE_COLOR_TRANSPARENT>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_SEPARATE_TRANSLUCENCY:
			_render_list_template<PASS_MODE_SEPARATE_TRANSLUCENCY>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_REACTIVE_OPAQUE:
			_render_list_template<PASS_MODE_REACTIVE_OPAQUE>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_SHADOW:
			_render_list_template<PASS_MODE_SHADOW>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_SHADOW_DP:
			_render_list_template<PASS_MODE_SHADOW_DP>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_DEPTH_MATERIAL:
			_render_list_template<PASS_MODE_DEPTH_MATERIAL>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_VOXEL:
			_render_list_template<PASS_MODE_VOXEL>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_COMPACT:
			_render_list_template<PASS_MODE_COMPACT>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_RSM:
			_render_list_template<PASS_MODE_RSM>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
		case PASS_MODE_MOTION_VECTORS:
			_render_list_template<PASS_MODE_MOTION_VECTORS>(p_draw_list, p_framebuffer_format, p_params, p_from_element, p_to_element);
			break;
	}
}

void RenderAngeUnified::_render_list_with_draw_list(RenderListParameters *p_params, RID p_framebuffer, BitField<RD::DrawFlags> p_draw_flags, const Vector<Color> &p_clear_color_values, float p_clear_depth_value, uint32_t p_clear_stencil_value, const Rect2 &p_region, const RenderDataRD *p_color_render_data) {
	const RenderDataRD *prev_active_render_data = active_render_data;
	RD::FramebufferFormatID fb_format = RD::get_singleton()->framebuffer_get_format(p_framebuffer);
	p_params->framebuffer_format = fb_format;
	if (_select_native_pass(p_params->pass_mode, p_params->view_count, p_params->defer_opaque_fog, fb_format, p_params->subpass, p_params->native_pass, p_params->write_reactive)) {
		if (p_color_render_data &&
				(p_params->native_pass.pass_mode == PASS_MODE_COLOR ||
						p_params->native_pass.pass_mode == PASS_MODE_COLOR_TRANSPARENT ||
						p_params->native_pass.pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY ||
						p_params->native_pass.pass_mode == PASS_MODE_MOTION_VECTORS ||
						p_params->native_pass.pass_mode == PASS_MODE_SHADOW ||
						p_params->native_pass.pass_mode == PASS_MODE_SHADOW_DP) &&
				p_params->view_count == 1 &&
				p_color_render_data->get_native_camera_source().is_valid()) {
			p_params->external_prepared_render_data = p_color_render_data;
			_prepare_external_color(*p_params);
		}
	}
	RD::DrawListID dl = RD::get_singleton()->draw_list_begin(p_framebuffer, p_draw_flags, p_clear_color_values, p_clear_depth_value, p_clear_stencil_value, p_region);
	_render_list(dl, fb_format, p_params, 0, p_params->element_count);
	RD::get_singleton()->draw_list_end();
	active_render_data = prev_active_render_data;
}

void RenderAngeUnified::_group_water_draws(LocalVector<WaterDraw> &r_draws, const RenderListParameters &p_params, Size2i p_size) const {
	// The instance buffer and element_info are in alpha order. Permute only
	// indices into those arrays, leaving the prepass and underside untouched.
	for (WaterDraw &draw : r_draws) {
		draw.has_local_lights = _water_has_local_lights(p_params.elements[draw.index], &p_params);
	}
	const float pad = 4.0f / MAX(1, MIN(p_size.x, p_size.y));
	const bool can_share = !p_params.water_zbin->projector && p_params.water_zbin->directional_size == p_params.water_zbin->has_light_size;
	uint32_t end = 0;
	while (end < r_draws.size()) {
		const uint32_t first = end++;
		const auto *head = p_params.elements[first];
		const auto *shader = head->shader;
		if (!shader->water_bounded_lights || shader->blend_mode != SceneShaderAngeUnified::ShaderData::BLEND_MODE_PREMULTIPLIED_ALPHA) {
			continue;
		}
		while (end < r_draws.size() && p_params.elements[end]->material == head->material && p_params.elements[end]->shader == shader) {
			++end;
		}
		// Disjoint water geometry can still overlap on screen. Do not move an
		// unlit surface ahead of a lit one if that could change premultiplied blending.
		Rect2 lit_bounds;
		bool have_lit = false;
		bool reorder = false;
		bool safe = true;
		for (uint32_t i = first; i < end; ++i) {
			const WaterDraw &draw = r_draws[i];
			const auto *instance = p_params.elements[draw.index]->owner;
			if (!draw.projected.is_finite() || !draw.projected.has_area() || !instance->transformed_aabb.is_finite() ||
					instance->mesh_instance.is_valid() || (instance->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH)) {
				safe = false;
				break;
			}
			if (draw.has_local_lights) {
				lit_bounds = have_lit ? lit_bounds.merge(draw.projected) : draw.projected;
				have_lit = true;
			} else if (have_lit) {
				if (lit_bounds.grow(pad).intersects(draw.projected, true)) {
					safe = false;
					break;
				}
				reorder = true;
			}
		}
		if (safe && reorder) {
			std::stable_partition(r_draws.ptr() + first, r_draws.ptr() + end,
					[](const WaterDraw &draw) { return !draw.has_local_lights; });
		} else if (!safe && can_share) {
			// Preserve order across overlaps. Bridge gaps between lit draws using
			// the same pipeline, but skip the entire grid loop via a draw-uniform bit.
			uint32_t begin_lit = first;
			uint32_t end_lit = end;
			while (begin_lit < end_lit && !r_draws[begin_lit].has_local_lights) {
				++begin_lit;
			}
			while (end_lit > begin_lit && !r_draws[end_lit - 1].has_local_lights) {
				--end_lit;
			}
			for (uint32_t i = begin_lit; i < end_lit; ++i) {
				r_draws[i].skip_grid = !r_draws[i].has_local_lights;
			}
		}
	}
}

bool RenderAngeUnified::_water_has_local_lights(const GeometryInstanceSurfaceDataCache *p_surface, const RenderListParameters *p_params) const {
	// The paired forward list is capped and can exclude lights that the grid includes.
	if (!p_surface->shader->can_cull_water_lights || p_params->view_count > 1) {
		return true;
	}
	if (!p_params->water_zbin->visible_types) {
		return false;
	}
	// Vertex displacement, skinning and GPU instances can exceed the source mesh bounds.
	const GeometryInstanceAngeUnified *inst = p_surface->owner;
	const AABB &bounds = inst->transformed_aabb;
	const bool test_bounds = (!p_surface->shader->uses_vertex || p_surface->shader->water_bounded_lights) && inst->mesh_instance.is_null() &&
			!(inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH) && bounds.is_finite() && bounds.has_surface();
	const AABB box = test_bounds ? zbin_view.xform(bounds) : AABB();
	const Vector3 end = box.get_end();
	const uint32_t count = MIN(scratch_zbin_entries.size(), ANGE_ZBIN_MAX_LIGHTS);
	for (uint32_t i = 0; i < count; i++) {
		const ZBinLightGrid::LightEntry &entry = scratch_zbin_entries[i];
		if (!(entry.cull_mask & inst->layer_mask)) {
			continue;
		}
		// Area lights use a half-precision closest point on the emitter.
		if (!test_bounds || (entry.packed_type_and_index >> 30) == 2u) {
			return true;
		}
		const Vector3 closest = entry.view_pos.clamp(box.position, end);
		const real_t radius = entry.radius + CMP_EPSILON * MAX(real_t(1), entry.view_pos.length());
		if (closest.distance_squared_to(entry.view_pos) <= radius * radius) {
			return true;
		}
	}
	return false;
}

// Shared by specialized draws and prewarm. Keep framebuffer, pass, shader
// selection and the reduced G-buffer feature set identical on both paths.
static _FORCE_INLINE_ void _specialize_gbuffer(SceneShaderAngeUnified::ShaderSpecialization &r_spec) {
	// G-buffer shading reads only decal, roughness, fog, luminance and
	// instance settings. Emission (including decals) needs fog alpha
	// only. Unshaded surfaces also consume the sun-scattered RGB.
	r_spec.use_light_projector = false;
	r_spec.use_light_soft_shadows = false;
	r_spec.use_directional_soft_shadows = false;
	r_spec.projector_use_mipmaps = false;
	r_spec.use_lightmap_bicubic_filter = false;
	r_spec.use_material_debanding = false;
	r_spec.scene_use_ambient_cubemap = false;
	r_spec.scene_use_reflection_cubemap = false;
	r_spec.soft_shadow_samples = 0;
	r_spec.penumbra_shadow_samples = 0;
	r_spec.packed_1 = 0;
}

static _FORCE_INLINE_ uint32_t _spatial_view_features(uint32_t p_features, bool p_gbuffer, bool p_opaque_forward) {
	if (p_gbuffer) {
		constexpr uint32_t kGBufferMask = SceneShaderAngeUnified::FWD_CAMERA_WATER |
				SceneShaderAngeUnified::FWD_NATIVE_HEIGHT_FOG |
				SceneShaderAngeUnified::FWD_AERIAL_PERSPECTIVE |
				SceneShaderAngeUnified::FWD_SKY_CAPTURE_BLEND |
				SceneShaderAngeUnified::FWD_WATER_WET;
		return p_features & kGBufferMask;
	}
	const uint32_t kNonWaterMask = SceneShaderAngeUnified::FWD_CAMERA_WATER |
			SceneShaderAngeUnified::FWD_CAPSULE_AO |
			SceneShaderAngeUnified::FWD_WORLD_GI |
			SceneShaderAngeUnified::FWD_VOXEL_LOBE_C0 |
			SceneShaderAngeUnified::FWD_SCREEN_GI |
			SceneShaderAngeUnified::FWD_WORLD_REFLECTIONS |
			SceneShaderAngeUnified::FWD_SDSM_ACTIVE |
			SceneShaderAngeUnified::FWD_NO_DEBUG_DISABLED |
			SceneShaderAngeUnified::FWD_PROBE_VOXEL_FALLBACK |
			SceneShaderAngeUnified::FWD_NATIVE_HEIGHT_FOG |
			SceneShaderAngeUnified::FWD_AERIAL_PERSPECTIVE |
			SceneShaderAngeUnified::FWD_SKY_CAPTURE_BLEND |
			(p_opaque_forward ? (SceneShaderAngeUnified::FWD_WATER_RECEIVER | SceneShaderAngeUnified::FWD_WATER_WAVE_FIELD | SceneShaderAngeUnified::FWD_WATER_CAUSTIC_CHROMA) : 0u);
	return p_features & kNonWaterMask;
}

static _FORCE_INLINE_ SceneShaderAngeUnified::ShaderVersion _spatial_shader_version(bool p_gbuffer, bool p_multiview, bool p_defer_fog, bool p_lightmap, bool p_reactive) {
	if (p_gbuffer) {
		if (p_defer_fog) {
			return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_GBUFFER_DEFER_FOG_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_GBUFFER_DEFER_FOG;
		} else {
			return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_GBUFFER_PASS_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_GBUFFER_PASS;
		}
	}
	if (p_reactive) {
		return p_multiview ? (p_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_REACTIVE_LIGHTMAP_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_REACTIVE_MULTIVIEW) : (p_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_REACTIVE_LIGHTMAP : SceneShaderAngeUnified::SHADER_VERSION_REACTIVE);
	}
	if (p_defer_fog) {
		if (p_lightmap) {
			return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_FOG_MASK_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_FOG_MASK;
		} else {
			return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_COLOR_FOG_MASK_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_COLOR_FOG_MASK;
		}
	} else if (p_lightmap) {
		return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_COLOR_PASS_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_COLOR_PASS;
	} else {
		return p_multiview ? SceneShaderAngeUnified::SHADER_VERSION_COLOR_PASS_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_COLOR_PASS;
	}
}

static _FORCE_INLINE_ void _set_spatial_target(SceneShaderAngeUnified::ShaderData::PipelineKey &r_key, RD::FramebufferFormatID p_format, uint32_t p_subpass, bool p_wireframe, bool p_indexed144) {
	r_key.framebuffer_format_id = p_format;
	r_key.wireframe = p_wireframe;
	r_key.render_pass = p_subpass;
	r_key.ubershader = 0;
	r_key.indexed144 = p_indexed144;
	r_key.instance192 = false;
	r_key.instance64 = false;
	r_key.half_res_add_zero_alpha = false;
}

void RenderAngeUnified::_queue_gbuffer_pipelines(RenderListParameters *p_params) {
	_render_list_template<PASS_MODE_GBUFFER, true>(RD::INVALID_ID, p_params->framebuffer_format, p_params, 0, p_params->element_count);
}

template <RenderAngeUnified::PassMode p_pass_mode, bool p_prepare>
void RenderAngeUnified::_render_list_template(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element) {
	RD *rd = RD::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();

	if constexpr (!p_prepare) {
		rd->draw_list_bind_uniform_set(p_draw_list, render_base_uniform_set, SCENE_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(p_draw_list, p_params->render_pass_uniform_set, RENDER_PASS_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(p_draw_list, scene_shader.default_vec4_xform_uniform_set, TRANSFORMS_UNIFORM_SET);
	}

	RID prev_material_uniform_set;
	RID prev_vertex_array_rd;
	RID prev_index_array_rd;
	RID prev_xforms_uniform_set = scene_shader.default_vec4_xform_uniform_set;
	bool should_request_redraw = false;

	SceneShaderAngeUnified::ShaderData *prev_shader = nullptr;
	SceneShaderAngeUnified::ShaderData::PipelineKey pipeline_key = {};
	SceneShaderAngeUnified::ShaderData::PipelineKey prev_pipeline_key = {};
	bool prev_pipeline_valid = false;
	uint32_t prev_pipeline_hash = 0;
	const GeometryInstanceAngeUnified *prev_ext_owner = nullptr;
	const void *prev_ext_surface = nullptr;
	const SceneShaderAngeUnified::MaterialData *prev_ext_material = nullptr;
	uint32_t prev_ext_base_index = 0;

	const bool shadow_pass = (p_pass_mode == PASS_MODE_SHADOW) || (p_pass_mode == PASS_MODE_SHADOW_DP);

	for (uint32_t i = p_from_element; i < p_to_element; i++) {
		const WaterDraw *water_draw = p_pass_mode == PASS_MODE_COLOR_TRANSPARENT && p_params->water_draws ? &p_params->water_draws[i] : nullptr;
		const uint32_t index = water_draw ? water_draw->index : i;
		const GeometryInstanceSurfaceDataCache *surf = p_params->elements[index];
		const RenderElementInfo &element_info = p_params->element_info[index];
		const GeometryInstanceAngeUnified *inst = surf->owner;
		if (inst->instance_count == 0 && surf->external_surface.get_profile() != RendererRD::ExternalOutputConfig::INDEXED_144) {
			continue;
		}
		if constexpr (p_pass_mode == PASS_MODE_MOTION_VECTORS) {
			if (p_params->alpha_motion_only) {
				if (!surf->material || !surf->material->postfx_motion_vectors) {
					continue;
				}
			} else if (p_params->dynamic_motion_only && !_is_moving_instance(surf)) {
				continue;
			}
		} else if constexpr (p_pass_mode == PASS_MODE_REACTIVE_OPAQUE) {
			if (!surf->material || surf->material->postfx_reactive <= 0.0f) {
				continue;
			}
		}

		SceneShaderAngeUnified::ShaderSpecialization pipeline_specialization = p_params->base_specialization;
		pipeline_specialization.multimesh = bool(inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH);
		pipeline_specialization.multimesh_format_2d = bool(inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D);
		pipeline_specialization.multimesh_has_color = bool(inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR);
		pipeline_specialization.multimesh_has_custom_data = bool(inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA);

		const bool water_zbin = p_params->water_zbin && surf->shader->single_layer_water;
		SceneState::PushConstant push_constant;
		push_constant.base_index = index + p_params->element_offset;
		if constexpr (p_pass_mode == PASS_MODE_GBUFFER) {
			push_constant.uv_offset_or_receiver_slot = surf->owner->receiver_mask_slot;
		} else if constexpr (p_pass_mode == PASS_MODE_DEPTH_MATERIAL) {
			push_constant.uv_offset_or_receiver_slot = (Math::make_half_float(p_params->uv_offset.y) << 16) | Math::make_half_float(p_params->uv_offset.x);
		} else {
			push_constant.uv_offset_or_receiver_slot = (p_pass_mode == PASS_MODE_COLOR ? 16u : 0u) | p_params->water_quality | (water_zbin ? 4u : 0u) | (p_params->lake_ppr && surf->material->lake_ppr ? 8u : 0u);
		}

		RID material_uniform_set;
		SceneShaderAngeUnified::ShaderData *shader = nullptr;
		void *mesh_surface = nullptr;

		if (shadow_pass) {
			material_uniform_set = surf->material_uniform_set_shadow;
			shader = surf->shader_shadow;
			mesh_surface = surf->surface_shadow ? surf->surface_shadow : surf->surface;
		} else {
			// Both transparency paths and opaque forward draws shade local lights and probes.
			if constexpr (p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT || p_pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY) {
				bool has_local_lights = element_info.has_local_lights;
				if (water_draw) {
					has_local_lights = water_draw->has_local_lights;
				} else if (water_zbin) {
					has_local_lights = p_params->water_underside || _water_has_local_lights(surf, p_params);
				}
				if (water_draw && water_draw->skip_grid) {
					push_constant.uv_offset_or_receiver_slot |= 32u; // SINGLE_LAYER_WATER skips the local-light loop.
				} else if (!has_local_lights) {
					pipeline_specialization.use_light_projector = false;
					pipeline_specialization.use_light_soft_shadows = water_zbin ? p_params->water_zbin->directional_size : inst->use_soft_shadow;
					pipeline_specialization.omni_lights = 0;
					pipeline_specialization.spot_lights = 0;
					pipeline_specialization.area_lights = 0;
				} else if (!water_zbin) {
					pipeline_specialization.use_light_projector = inst->use_projector;
					pipeline_specialization.use_light_soft_shadows = inst->use_soft_shadow;
					pipeline_specialization.omni_lights = element_info.omni_lights;
					pipeline_specialization.spot_lights = element_info.spot_lights;
					pipeline_specialization.area_lights = element_info.area_lights;
				}
				pipeline_specialization.reflection_probes = SceneShaderAngeUnified::shader_count_for(p_params->allow_reflection_probes ? inst->reflection_probe_count : 0);
				const bool allow_decals = !(inst->data && inst->data->base_type == RSE::INSTANCE_PARTICLES);
				pipeline_specialization.decals = allow_decals && ((inst->decals_count > 0) || (element_info.has_decals != 0));
			} else if constexpr (p_pass_mode == PASS_MODE_GBUFFER) {
				_specialize_gbuffer(pipeline_specialization);
				const bool allow_decals = !(inst->data && inst->data->base_type == RSE::INSTANCE_PARTICLES);
				pipeline_specialization.decals = allow_decals && ((inst->decals_count > 0) || (element_info.has_decals != 0));
			} else {
				pipeline_specialization.use_light_projector = false;
				pipeline_specialization.use_light_soft_shadows = false;
				pipeline_specialization.omni_lights = 0;
				pipeline_specialization.spot_lights = 0;
				pipeline_specialization.area_lights = 0;
				pipeline_specialization.reflection_probes = 0;
				pipeline_specialization.decals = false;
			}

#ifdef DEBUG_ENABLED
			if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_LIGHTING)) {
				material_uniform_set = scene_shader.default_material_uniform_set;
				shader = scene_shader.default_material_shader_ptr;
			} else if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW)) {
				material_uniform_set = scene_shader.overdraw_material_uniform_set;
				shader = scene_shader.overdraw_material_shader_ptr;
			} else {
#endif
				material_uniform_set = surf->material_uniform_set;
				shader = surf->shader;
				if constexpr (!p_prepare) {
					surf->material->set_as_used();
				}
#ifdef DEBUG_ENABLED
			}
#endif
			mesh_surface = surf->surface;
		}

		if (!mesh_surface) {
			continue;
		}
		if (!p_prepare && shader->uses_time) {
			should_request_redraw = true;
		}

		if (surf->external_surface_index != UINT32_MAX) {
			if constexpr (p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT ||
					p_pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY || p_pass_mode == PASS_MODE_SHADOW ||
					p_pass_mode == PASS_MODE_SHADOW_DP || p_pass_mode == PASS_MODE_MOTION_VECTORS) {
				const bool prepared_only = p_params->external_prepared_render_data != nullptr;
				const RenderDataRD *external_render_data = prepared_only ? p_params->external_prepared_render_data : active_render_data;
				if (!external_render_data || surf->external_surface.is_empty() ||
						(p_pass_mode == PASS_MODE_MOTION_VECTORS && (p_params->alpha_motion_only || surf->external_surface.get_motion() != RendererRD::ExternalOutputConfig::REQUIRED))) {
					prev_ext_owner = nullptr;
					continue;
				}
				if (p_params->native_pass.version == SceneShaderAngeUnified::SHADER_VERSION_MAX ||
						p_params->native_pass.framebuffer_format != p_framebuffer_format ||
						p_params->native_pass.subpass != p_params->subpass) {
					if (!_select_native_pass(p_pass_mode, p_params->view_count, p_params->defer_opaque_fog, p_framebuffer_format, p_params->subpass, p_params->native_pass, p_params->write_reactive)) {
						prev_ext_owner = nullptr;
						continue;
					}
				}
				NativeSurfacePipelineSelection selected;
				if (!_select_native_surface_pipeline(*p_params, index, {}, selected) || !selected.shader || !selected.mesh_surface) {
					prev_ext_owner = nullptr;
					continue;
				}
				if (surf->owner == prev_ext_owner && surf->surface == prev_ext_surface && surf->material == prev_ext_material) {
					push_constant.base_index = prev_ext_base_index;
				} else {
					prev_ext_owner = surf->owner;
					prev_ext_surface = surf->surface;
					prev_ext_material = surf->material;
					prev_ext_base_index = push_constant.base_index;
				}
				const auto external_request = _external_pipeline_request(*p_params, *surf, selected);
				const auto external_cull_variant = (external_request.pass == RendererRD::ExternalPacketPass::SHADOW && external_request.double_sided_shadow)
						? SceneShaderAngeUnified::ShaderData::CULL_VARIANT_DOUBLE_SIDED
						: (external_request.reverse_cull ? SceneShaderAngeUnified::ShaderData::CULL_VARIANT_REVERSED : SceneShaderAngeUnified::ShaderData::CULL_VARIANT_NORMAL);
				const RD::PolygonCullMode external_cull_mode = selected.shader->get_cull_mode_from_cull_variant(external_cull_variant);
				struct ExternalPushContext {
					SceneState::PushConstant *push;
					const SceneShaderAngeUnified::ShaderSpecialization *specialization;
					RD::PolygonCullMode cull_mode;
				} push_context = { &push_constant, &pipeline_specialization, external_cull_mode };
				push_constant.multimesh_motion_vectors_current_offset = 0;
				push_constant.multimesh_motion_vectors_previous_offset = 0;
				using ExternalDrawPreparation = RendererRD::ParticlesStorage::ExternalDrawPreparation;
				const bool is_color_or_motion_pass = (p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT || p_pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY || p_pass_mode == PASS_MODE_MOTION_VECTORS);
				const ExternalDrawPreparation draw_preparation = (prepared_only || !is_color_or_motion_pass) ? ExternalDrawPreparation::PREPARED_ONLY : ExternalDrawPreparation::PREPARE_FOR_DRAW;
				const Error external_error = particles_storage->particles_external_draw(
						surf->external_surface,
						external_render_data,
						p_draw_list,
						external_request,
						+[](void *renderer, const RendererRD::ExternalSurfaceSelection &surface, const RendererRD::ExternalPacketViewLease &view, const RendererRD::ExternalPacketPipelineRequest &request, const RendererRD::ExternalPipelinePreparation *&out) {
							return static_cast<RenderAngeUnified *>(renderer)->external_pipeline_prepare_for_view(surface, view, request, out);
						},
						this,
						+[](void *context, const RendererRD::ExternalPacketBinding &binding, const void *&out_push, uint32_t &out_bytes) {
							auto &selected_push = *static_cast<ExternalPushContext *>(context);
							out_push = selected_push.push;
							if (binding.uses_ubershader()) {
								selected_push.push->ubershader.specialization = *selected_push.specialization;
								selected_push.push->ubershader.constants = {};
								selected_push.push->ubershader.constants.cull_mode = selected_push.cull_mode;
								out_bytes = sizeof(SceneState::PushConstant);
							} else {
								out_bytes = sizeof(SceneState::PushConstant) - sizeof(SceneState::PushConstantUbershader);
							}
							return OK;
						},
						&push_context,
						draw_preparation);
				if (external_error != ERR_UNAVAILABLE) {
					prev_pipeline_valid = false;
					prev_shader = nullptr;
					prev_pipeline_hash = 0;
					prev_vertex_array_rd = RID();
					prev_index_array_rd = RID();
					prev_xforms_uniform_set = RID();
					prev_material_uniform_set = RID();
				}
				if (external_error != OK) {
					prev_ext_owner = nullptr;
				}
			}
			continue;
		}
		prev_ext_owner = nullptr;

		SceneShaderAngeUnified::ShaderData::CullVariant cull_variant;
		if (p_pass_mode == PASS_MODE_DEPTH_MATERIAL || p_pass_mode == PASS_MODE_RSM || p_pass_mode == PASS_MODE_VOXEL || (shadow_pass && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS))) {
			cull_variant = SceneShaderAngeUnified::ShaderData::CULL_VARIANT_DOUBLE_SIDED;
		} else {
			bool mirror = surf->owner->mirror;
			if (p_params->reverse_cull) {
				mirror = !mirror;
			}
			cull_variant = mirror ? SceneShaderAngeUnified::ShaderData::CULL_VARIANT_REVERSED : SceneShaderAngeUnified::ShaderData::CULL_VARIANT_NORMAL;
		}

		pipeline_key.water_depth_write = p_params->water_depth_write;
		pipeline_key.primitive_type = surf->primitive;
		uint32_t draw_forward_features = 0u;
		if constexpr (p_pass_mode == PASS_MODE_GBUFFER) {
			draw_forward_features = _spatial_view_features(p_params->forward_features, true, false);
		} else if constexpr (p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT || p_pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY) {
			if (p_params->water_prepass_version == SceneShaderAngeUnified::SHADER_VERSION_MAX && !p_params->water_underside) {
				if (shader->single_layer_water) {
					constexpr uint32_t kWaterBaseMask = SceneShaderAngeUnified::FWD_CAMERA_WATER |
							SceneShaderAngeUnified::FWD_CAPSULE_AO |
							SceneShaderAngeUnified::FWD_WORLD_GI |
							SceneShaderAngeUnified::FWD_VOXEL_LOBE_C0 |
							SceneShaderAngeUnified::FWD_SDSM_ACTIVE |
							SceneShaderAngeUnified::FWD_NO_DEBUG_DISABLED |
							SceneShaderAngeUnified::FWD_PROBE_VOXEL_FALLBACK |
							SceneShaderAngeUnified::FWD_NATIVE_HEIGHT_FOG |
							SceneShaderAngeUnified::FWD_AERIAL_PERSPECTIVE |
							SceneShaderAngeUnified::FWD_SKY_CAPTURE_BLEND |
							SceneShaderAngeUnified::FWD_WATER_HIGH_TIER;
					draw_forward_features = p_params->forward_features & kWaterBaseMask;
					if (!p_params->water_input && (p_params->forward_features & SceneShaderAngeUnified::FWD_WATER_REFLECTION) != 0u) {
						draw_forward_features |= SceneShaderAngeUnified::FWD_WATER_REFLECTION;
						draw_forward_features |= p_params->forward_features & SceneShaderAngeUnified::FWD_WATER_REFRACTION_CHROMA;
						if (p_params->lake_ppr && surf->material->lake_ppr) {
							draw_forward_features |= SceneShaderAngeUnified::FWD_WATER_LAKE_PPR;
						}
						if (p_params->water_quality >= 2u) {
							draw_forward_features |= SceneShaderAngeUnified::FWD_WATER_HIGH_REFL;
						}
					}
				} else {
					draw_forward_features = _spatial_view_features(p_params->forward_features, false, p_pass_mode == PASS_MODE_COLOR);
				}
				if (pipeline_specialization.omni_lights || pipeline_specialization.spot_lights) {
					draw_forward_features |= p_params->forward_features & SceneShaderAngeUnified::FWD_PUNCTUAL_SHADOWS;
				}
			}
		}
		// The underside also calls camera_water_transport_ray, independently of FWD_CAMERA_WATER.
		if (p_params->water_underside || (draw_forward_features & SceneShaderAngeUnified::FWD_CAMERA_WATER)) {
			draw_forward_features |= p_params->forward_features & SceneShaderAngeUnified::FWD_WATER_SHAFTS_PRECOMPUTED;
		}
		RID xforms_uniform_set = surf->owner->transforms_uniform_set.is_valid() ? surf->owner->transforms_uniform_set : scene_shader.default_vec4_xform_uniform_set;

		switch (p_pass_mode) {
			case PASS_MODE_GBUFFER: {
				if (shader->unshaded && !p_params->defer_opaque_fog && pipeline_specialization.use_fog_sun_scatter) {
					pipeline_specialization.directional_lights = p_params->base_specialization.directional_lights;
				}
				pipeline_key.version = _spatial_shader_version(true, p_params->view_count > 1, p_params->defer_opaque_fog, false, false);
			} break;
			case PASS_MODE_COLOR:
			case PASS_MODE_COLOR_TRANSPARENT: {
				if (p_params->water_underside) {
					pipeline_key.version = p_params->water_input ? SceneShaderAngeUnified::SHADER_VERSION_WATER_UNDERSIDE_SUBPASS : SceneShaderAngeUnified::SHADER_VERSION_WATER_UNDERSIDE;
				} else if (p_params->water_prepass_version != SceneShaderAngeUnified::SHADER_VERSION_MAX) {
					pipeline_key.version = p_params->water_prepass_version;
				} else if (p_params->water_input) {
					pipeline_key.version = shader->water_subpass_version(element_info.uses_lightmap, p_params->water_subpass_early_z);
				} else if (p_params->water_early_z && shader->water_early_z) {
					pipeline_key.version = element_info.uses_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_WATER_EARLY_Z : SceneShaderAngeUnified::SHADER_VERSION_WATER_EARLY_Z;
				} else {
					pipeline_key.version = _spatial_shader_version(false, p_params->view_count > 1, p_params->defer_opaque_fog, element_info.uses_lightmap, false);
				}
				if (p_params->write_reactive && p_params->water_underside) {
					pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_WATER_UNDERSIDE_REACTIVE;
				} else if (p_params->write_reactive && p_params->water_early_z && shader->water_early_z) {
					pipeline_key.version = element_info.uses_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_LIGHTMAP_WATER_EARLY_Z_REACTIVE : SceneShaderAngeUnified::SHADER_VERSION_WATER_EARLY_Z_REACTIVE;
				} else if (p_params->write_reactive) {
					pipeline_key.version = _spatial_shader_version(false, p_params->view_count > 1, false, element_info.uses_lightmap, true);
				}
			} break;
			case PASS_MODE_SEPARATE_TRANSLUCENCY: {
				pipeline_key.version = p_params->view_count > 1 ? (element_info.uses_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY_LIGHTMAP_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY_MULTIVIEW) : (element_info.uses_lightmap ? SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY_LIGHTMAP : SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY);
			} break;
			case PASS_MODE_REACTIVE_OPAQUE: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderAngeUnified::SHADER_VERSION_REACTIVE_OPAQUE_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_REACTIVE_OPAQUE;
			} break;
			case PASS_MODE_SHADOW: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS;
			} break;
			case PASS_MODE_SHADOW_DP: {
				pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS_DP;
			} break;
			case PASS_MODE_DEPTH_MATERIAL: {
				pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_DEPTH_PASS_WITH_MATERIAL;
			} break;
			case PASS_MODE_VOXEL: {
				pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_VOXEL_PASS;
			} break;
			case PASS_MODE_COMPACT: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderAngeUnified::SHADER_VERSION_COMPACT_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_COMPACT;
			} break;
			case PASS_MODE_RSM: {
				pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_RSM_PASS;
			} break;
			case PASS_MODE_MOTION_VECTORS: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderAngeUnified::SHADER_VERSION_MOTION_VECTORS_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_MOTION_VECTORS;
			} break;
		}

		_set_spatial_target(pipeline_key, p_framebuffer_format, p_params->subpass, p_params->force_wireframe, mesh_storage->mesh_surface_is_external(mesh_surface));

		const bool emulate_point_size = shader->uses_point_size && scene_shader.emulate_point_size;
		const RD::PolygonCullMode cull_mode = shader->get_cull_mode_from_cull_variant(cull_variant);
		RD::VertexFormatID vertex_format = -1;
		RID pipeline_rd;
		RID vertex_array_rd;
		RID index_array_rd;
		uint32_t ubershader_iterations = disable_ubershaders ? 1 : 2;
		bool pipeline_valid = false;

		const bool material_set_required = shader->ubo_size > 0 || !shader->texture_uniforms.is_empty();
		if (material_set_required && (!material_uniform_set.is_valid() || !rd->uniform_set_is_valid(material_uniform_set))) {
			if constexpr (p_pass_mode == PASS_MODE_SHADOW) {
				p_params->incomplete_shadow = true;
			}
			should_request_redraw = true;
			continue;
		}

		while (pipeline_key.ubershader < ubershader_iterations) {
			uint64_t input_mask = shader->get_vertex_input_mask(pipeline_key.version, pipeline_key.ubershader, pipeline_key.indexed144);
			if (surf->owner->mesh_instance.is_valid()) {
				mesh_storage->mesh_instance_surface_get_vertex_arrays_and_format(surf->owner->mesh_instance, surf->surface_index, input_mask, p_pass_mode == PASS_MODE_MOTION_VECTORS, emulate_point_size, vertex_array_rd, vertex_format);
			} else {
				const uint8_t va_flags = 1u | ((p_pass_mode == PASS_MODE_MOTION_VECTORS) ? 2u : 0u) | (emulate_point_size ? 4u : 0u);
				GeometryInstanceSurfaceDataCache::VertexArrayCache &vac = surf->va_cache[shadow_pass ? 1 : 0];
				if (likely(vac.flags == va_flags && vac.input_mask == input_mask)) {
					vertex_array_rd = vac.vertex_array_rd;
					vertex_format = vac.vertex_format;
				} else {
					mesh_storage->mesh_surface_get_vertex_arrays_and_format(mesh_surface, input_mask, p_pass_mode == PASS_MODE_MOTION_VECTORS, emulate_point_size, vertex_array_rd, vertex_format);
					vac.input_mask = input_mask;
					vac.flags = va_flags;
					vac.vertex_array_rd = vertex_array_rd;
					vac.vertex_format = vertex_format;
				}
			}

			pipeline_key.vertex_format_id = vertex_format;
			if (pipeline_key.ubershader) {
				pipeline_key.shader_specialization = {};
				pipeline_key.forward_features = 0u;
				pipeline_key.cull_mode = RD::POLYGON_CULL_DISABLED;
			} else {
				pipeline_key.shader_specialization = pipeline_specialization;
				pipeline_key.forward_features = draw_forward_features;
				pipeline_key.cull_mode = cull_mode;
			}

			// Queue the existing fused PSO during the full-quality draw. Its
			// specialization and vertex inputs match the split pass; only the
			// framebuffer/subpass and water's depth input change.
			if (p_params->fused_subpass >= 0 && !pipeline_key.ubershader) {
				auto fused = pipeline_key;
				fused.framebuffer_format_id = p_params->fused_format;
				fused.render_pass = p_params->fused_subpass;
				if (p_params->water_depth_write) {
					fused.version = shader->water_subpass_version(element_info.uses_lightmap, p_params->water_subpass_early_z);
					fused.forward_features &= ~(SceneShaderAngeUnified::FWD_WATER_REFLECTION | SceneShaderAngeUnified::FWD_WATER_LAKE_PPR | SceneShaderAngeUnified::FWD_WATER_HIGH_REFL | SceneShaderAngeUnified::FWD_WATER_REFRACTION_CHROMA);
				}
				const uint32_t hash = fused.hash();
				const uint32_t generation = shader->pipeline_hash_map.get_clear_generation();
				if (surf->fused_hash != hash || surf->fused_generation != generation) {
					shader->pipeline_hash_map.compile_pipeline(fused, hash, RSE::PIPELINE_SOURCE_SURFACE, false);
					surf->fused_hash = hash;
					surf->fused_generation = generation;
				}
			}

			if (likely(prev_pipeline_valid && shader == prev_shader &&
						pipeline_key.vertex_format_id == prev_pipeline_key.vertex_format_id &&
						pipeline_key.cull_mode == prev_pipeline_key.cull_mode &&
						pipeline_key.primitive_type == prev_pipeline_key.primitive_type &&
						pipeline_key.version == prev_pipeline_key.version &&
						pipeline_key.ubershader == prev_pipeline_key.ubershader &&
						pipeline_key.indexed144 == prev_pipeline_key.indexed144 &&
						pipeline_key.forward_features == prev_pipeline_key.forward_features &&
						pipeline_key.shader_specialization.packed_0 == prev_pipeline_key.shader_specialization.packed_0 &&
						pipeline_key.shader_specialization.packed_1 == prev_pipeline_key.shader_specialization.packed_1 &&
						pipeline_key.shader_specialization.packed_2 == prev_pipeline_key.shader_specialization.packed_2)) {
				pipeline_valid = true;
				break;
			}

			if (likely(pipeline_key.ubershader == 0)) {
				GeometryInstanceSurfaceDataCache::PsoCache &pc = surf->pso_cache[shadow_pass ? 1 : 0];
				if (likely(pc.valid && pc.shader == shader && pc.pipeline_version == shader->pipeline_hash_map.get_clear_generation() && pc.key == pipeline_key)) {
					pipeline_rd = pc.pipeline;
					pipeline_valid = true;
					prev_shader = shader;
					prev_pipeline_key = pipeline_key;
					prev_pipeline_valid = true;
					prev_pipeline_hash = 0;
					break;
				}
			}

			uint32_t pipeline_hash = pipeline_key.hash();
			if constexpr (p_prepare) {
				shader->pipeline_hash_map.compile_pipeline(pipeline_key, pipeline_hash, RSE::PIPELINE_SOURCE_SPECIALIZATION, true);
				break;
			}
			if (shader != prev_shader || pipeline_hash != prev_pipeline_hash || prev_pipeline_hash == 0) {
				RSE::PipelineSource src = pipeline_key.ubershader ? RSE::PIPELINE_SOURCE_DRAW : RSE::PIPELINE_SOURCE_SPECIALIZATION;
				// Only after both draw caches miss. IDs are session-local, the
				// source fingerprint is for cross-run correlation, never a key.
				QA_PIPELINE_SCOPE(qa_draw, "draw/%u/%u/s%llx/m%u/g%u/i%u/c%lld",
						(unsigned)p_pass_mode, pipeline_hash, (unsigned long long)shader->code.hash64(),
						((unsigned)surf->sort.material_id_hi << 24) | (unsigned)surf->sort.material_id_lo,
						(unsigned)surf->sort.geometry_id, surf->surface_index,
						(long long)qa_pipeline_input_bytes.load(std::memory_order_relaxed));
#ifdef ANDROID_ENABLED
				// QA only. Identify the producer on a draw miss. Do not log user
				// paths, shader source, material values or scene node names.
				QA_PIPELINE_SCOPE(qa_surface, "surface/t%u/v%u/n%u/f%llx/a%llu/l%x/w%x/s%u/o%u",
						inst->data ? (unsigned)inst->data->base_type : 0,
						(unsigned)mesh_storage->mesh_surface_get_vertex_count(mesh_surface),
						(unsigned)mesh_storage->mesh_surface_get_vertices_drawn_count(mesh_surface),
						(unsigned long long)mesh_storage->mesh_surface_get_format(mesh_surface),
						(unsigned long long)(RSG::rasterizer->get_frame_number() - surf->qa_created_frame),
						(unsigned)inst->layer_mask, shader->qa_warmup_state,
						(unsigned)(inst->data && inst->data->skeleton.is_valid()),
						(unsigned)(inst->data && inst->data->material_override.is_valid()));
				QA_PIPELINE_SCOPE(qa_kind, "kind/c%u/b%u/u%u/z%u/a%u/d%u/t%u/g%u/p%llx",
						(unsigned)shader->code.length(), (unsigned)shader->blend_mode, (unsigned)shader->unshaded,
						(unsigned)shader->depth_draw, (unsigned)shader->uses_alpha_pass(), (unsigned)shader->depth_test,
						(unsigned)shader->texture_uniforms.size(), (unsigned)shader->uniforms.size(),
						(unsigned long long)shader->path.get_file().hash64());
				String qa_symbols;
				if (ATrace_isEnabled()) {
					for (const auto &entry : shader->uniforms) {
						const String symbol = entry.key;
						if (symbol.is_valid_ascii_identifier() && symbol.length() <= 40) {
							qa_symbols += "/" + symbol;
						}
						if (qa_symbols.length() > 84) {
							break;
						}
					}
				}
				QA_PIPELINE_SCOPE(qa_interface, "uniforms%s", qa_symbols.utf8().get_data());
				QA_PIPELINE_SCOPE(qa_offer, "offer/%u/%llu/%llu/%llu", shader->qa_last_offer,
						(unsigned long long)shader->qa_offer_frame, (unsigned long long)shader->qa_ready_frame,
						(unsigned long long)RSG::rasterizer->get_frame_number());
#endif
				pipeline_rd = shader->pipeline_hash_map.get_pipeline(pipeline_key, pipeline_hash, pipeline_key.ubershader == (ubershader_iterations - 1), src);
				if (pipeline_rd.is_valid()) {
					if (likely(pipeline_key.ubershader == 0)) {
						GeometryInstanceSurfaceDataCache::PsoCache &pc = surf->pso_cache[shadow_pass ? 1 : 0];
						pc.pipeline_version = shader->pipeline_hash_map.get_clear_generation();
						pc.shader = shader;
						pc.key = pipeline_key;
						pc.pipeline = pipeline_rd;
						pc.valid = true;
					}
					pipeline_valid = true;
					prev_shader = shader;
					prev_pipeline_key = pipeline_key;
					prev_pipeline_valid = true;
					prev_pipeline_hash = pipeline_hash;
					break;
				} else if (pipeline_key.ubershader == 1) {
					pipeline_key.ubershader = 0;
					ubershader_iterations = 1;
				} else {
					pipeline_key.ubershader++;
				}
			} else {
				pipeline_valid = true;
				prev_pipeline_key = pipeline_key;
				prev_pipeline_valid = true;
				break;
			}
		}
		if constexpr (p_prepare) {
			continue;
		}

		if constexpr (p_pass_mode == PASS_MODE_SHADOW) {
			// Never retain an incomplete draw or an interim ubershader result.
			if (!pipeline_valid || pipeline_key.ubershader) {
				p_params->incomplete_shadow = true;
			}
		}
		if (pipeline_valid) {
			index_array_rd = emulate_point_size ? RID() : mesh_storage->mesh_surface_get_index_array(mesh_surface, element_info.lod_index);
			if (prev_vertex_array_rd != vertex_array_rd) {
				rd->draw_list_bind_vertex_array(p_draw_list, vertex_array_rd);
				prev_vertex_array_rd = vertex_array_rd;
			}
			if (prev_index_array_rd != index_array_rd) {
				if (index_array_rd.is_valid()) {
					rd->draw_list_bind_index_array(p_draw_list, index_array_rd);
				}
				prev_index_array_rd = index_array_rd;
			}
			if (pipeline_rd.is_valid()) {
				rd->draw_list_bind_render_pipeline(p_draw_list, pipeline_rd);
			}
			if (xforms_uniform_set.is_valid() && prev_xforms_uniform_set != xforms_uniform_set) {
				rd->draw_list_bind_uniform_set(p_draw_list, xforms_uniform_set, TRANSFORMS_UNIFORM_SET);
				prev_xforms_uniform_set = xforms_uniform_set;
			}
			if (material_uniform_set != prev_material_uniform_set) {
				if (material_uniform_set.is_valid() && rd->uniform_set_is_valid(material_uniform_set)) {
					rd->draw_list_bind_uniform_set(p_draw_list, material_uniform_set, MATERIAL_UNIFORM_SET);
				}
				prev_material_uniform_set = material_uniform_set;
			}

			if (surf->owner->base_flags & INSTANCE_DATA_FLAG_PARTICLES) {
				particles_storage->particles_get_instance_buffer_motion_vectors_offsets(surf->owner->data->base, push_constant.multimesh_motion_vectors_current_offset, push_constant.multimesh_motion_vectors_previous_offset);
			} else if (surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH) {
				mesh_storage->_multimesh_get_motion_vectors_offsets(surf->owner->data->base, push_constant.multimesh_motion_vectors_current_offset, push_constant.multimesh_motion_vectors_previous_offset);
			} else {
				push_constant.multimesh_motion_vectors_current_offset = 0;
				push_constant.multimesh_motion_vectors_previous_offset = 0;
			}

			size_t pc_size = 0;
			if (pipeline_key.ubershader) {
				pc_size = sizeof(SceneState::PushConstant);
				push_constant.ubershader.specialization = pipeline_specialization;
				push_constant.ubershader.constants = {};
				push_constant.ubershader.constants.cull_mode = cull_mode;
			} else {
				pc_size = sizeof(SceneState::PushConstant) - sizeof(SceneState::PushConstantUbershader);
			}
			rd->draw_list_set_push_constant(p_draw_list, &push_constant, pc_size);

			uint32_t instance_count = surf->owner->instance_count > 1 ? surf->owner->instance_count : 1;
			if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_PARTICLE_TRAILS) {
				instance_count /= MAX(1u, surf->owner->trail_steps);
			}

			bool indirect = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT);
			uint32_t coalesced = 1;
			if (!emulate_point_size && !indirect && !water_draw &&
					!(surf->owner->base_flags & (INSTANCE_DATA_FLAG_MULTIMESH | INSTANCE_DATA_FLAG_PARTICLES)) &&
					surf->owner->instance_count == 1 &&
					surf->external_surface_index == UINT32_MAX &&
					!shader->uses_instance_id &&
					!surf->owner->mesh_instance.is_valid() &&
					!shader->single_layer_water) {
				const bool base_double_sided_shadow = (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) != 0;
				const bool base_has_decals = inst->decals_count > 0;
				for (uint32_t j = i + 1; j < p_to_element; j++) {
					const GeometryInstanceSurfaceDataCache *ns = p_params->elements[j];
					const GeometryInstanceAngeUnified *ni = ns->owner;
					if (ni->instance_count != 1 || ns->external_surface_index != UINT32_MAX ||
							(ni->base_flags & (INSTANCE_DATA_FLAG_MULTIMESH | INSTANCE_DATA_FLAG_PARTICLES)) ||
							ni->mesh_instance.is_valid() || ns->primitive != surf->primitive) {
						break;
					}
					if constexpr (p_pass_mode == PASS_MODE_MOTION_VECTORS) {
						if (p_params->alpha_motion_only) {
							if (!ns->material || !ns->material->postfx_motion_vectors) {
								break;
							}
						} else if (p_params->dynamic_motion_only && !_is_moving_instance(ns)) {
							break;
						}
					} else if constexpr (p_pass_mode == PASS_MODE_REACTIVE_OPAQUE) {
						if (!ns->material || ns->material->postfx_reactive <= 0.0f) {
							break;
						}
					}
					const RenderElementInfo &ninfo = p_params->element_info[j];
					if (shadow_pass) {
						void *n_mesh_surface = ns->surface_shadow ? ns->surface_shadow : ns->surface;
						if (ns->shader_shadow != shader || ns->material_uniform_set_shadow != material_uniform_set ||
								n_mesh_surface != mesh_surface || ninfo.lod_index != element_info.lod_index) {
							break;
						}
						const bool n_double_sided = (ns->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) != 0;
						if (n_double_sided != base_double_sided_shadow || (!base_double_sided_shadow && ni->mirror != inst->mirror)) {
							break;
						}
					} else {
						if (ns->surface != mesh_surface || ninfo.value != element_info.value) {
							break;
						}
#ifdef DEBUG_ENABLED
						if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_LIGHTING || get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW)) {
							if (ns->shader->uses_instance_id) {
								break;
							}
						} else
#endif
						{
							if (ns->shader != shader || ns->material_uniform_set != material_uniform_set) {
								break;
							}
						}
						if constexpr (p_pass_mode != PASS_MODE_DEPTH_MATERIAL && p_pass_mode != PASS_MODE_RSM && p_pass_mode != PASS_MODE_VOXEL) {
							if (ni->mirror != inst->mirror) {
								break;
							}
						}
						if constexpr (p_pass_mode == PASS_MODE_GBUFFER) {
							if (ni->receiver_mask_slot != inst->receiver_mask_slot || (ni->decals_count > 0) != base_has_decals) {
								break;
							}
						} else if constexpr (p_pass_mode == PASS_MODE_COLOR || p_pass_mode == PASS_MODE_COLOR_TRANSPARENT || p_pass_mode == PASS_MODE_SEPARATE_TRANSLUCENCY) {
							if (ni->use_projector != inst->use_projector || ni->use_soft_shadow != inst->use_soft_shadow ||
									(ni->decals_count > 0) != base_has_decals ||
									uint32_t(SceneShaderAngeUnified::shader_count_for(p_params->allow_reflection_probes ? ni->reflection_probe_count : 0)) != pipeline_specialization.reflection_probes) {
								break;
							}
						}
					}
					const RID n_xforms = ni->transforms_uniform_set.is_valid() ? ni->transforms_uniform_set : scene_shader.default_vec4_xform_uniform_set;
					if (n_xforms != xforms_uniform_set) {
						break;
					}
					if constexpr (!p_prepare) {
						if (!shadow_pass && ns->material) {
							ns->material->set_as_used();
						}
					}
					coalesced++;
				}
			}

			if (emulate_point_size) {
				rd->draw_list_draw(p_draw_list, false, mesh_storage->mesh_surface_get_vertex_count(mesh_surface), instance_count * 6);
			} else if (indirect) {
				rd->draw_list_draw_indirect(p_draw_list, index_array_rd.is_valid(), mesh_storage->_multimesh_get_command_buffer_rd_rid(surf->owner->data->base), surf->surface_index * sizeof(uint32_t) * mesh_storage->INDIRECT_MULTIMESH_COMMAND_STRIDE, 1, 0);
			} else {
				rd->draw_list_draw(p_draw_list, index_array_rd.is_valid(), coalesced > 1 ? coalesced : instance_count);
			}
			if (coalesced > 1) {
				i += coalesced - 1;
			}
		}
	}

	if (should_request_redraw) {
		RenderingServerDefault::redraw_request();
	}
}

/* Geometry Instance & Surface Pipeline Compilation */

RenderGeometryInstance *RenderAngeUnified::geometry_instance_create(RID p_base) {
	RSE::InstanceType type = RSG::utilities->get_base_type(p_base);
	ERR_FAIL_COND_V(!((1 << type) & RSE::INSTANCE_GEOMETRY_MASK), nullptr);

	GeometryInstanceAngeUnified *ginstance = geometry_instance_alloc.alloc();
	ginstance->data = memnew(GeometryInstanceAngeUnified::Data);
	ginstance->data->base = p_base;
	ginstance->data->base_type = type;
	ginstance->data->dependency_tracker.userdata = ginstance;
	ginstance->data->dependency_tracker.changed_callback = _geometry_instance_dependency_changed;
	ginstance->data->dependency_tracker.deleted_callback = _geometry_instance_dependency_deleted;
	ginstance->_mark_dirty();
	return ginstance;
}

void RenderAngeUnified::GeometryInstanceAngeUnified::set_transform(const Transform3D &p_transform, const AABB &p_aabb, const AABB &p_transformed_aabb) {
	uint64_t frame = RSG::rasterizer->get_frame_number();
	// Bounds participate in LOD selection even with an unchanged transform.
	if (transform != p_transform || transformed_aabb != p_transformed_aabb) {
		shadow_revision++;
		if (dir_static_cascade_mask != 0) {
			dir_static_cascade_mask = 0;
			RendererUtilities::bump_static_shadow_mutation_epoch();
		}
	}
	// Culling can refresh bounds without changing the world transform.
	if (frame != prev_transform_change_frame && transform != p_transform) {
		prev_transform = transform;
		memcpy(prev_transform_3x4, transform_3x4, sizeof(prev_transform_3x4));
		prev_transform_change_frame = frame;
		prev_transform_dirty = true;
	}
	if (transform != p_transform) {
		voxel_revision = ++RenderAngeUnified::get_singleton()->voxel_revision;
	}
	RenderGeometryInstanceBase::set_transform(p_transform, p_aabb, p_transformed_aabb);
	RendererRD::MaterialStorage::store_transform_transposed_3x4(transform, transform_3x4);
}

void RenderAngeUnified::GeometryInstanceAngeUnified::set_use_lightmap(RID p_lightmap_instance, const Rect2 &p_lightmap_uv_scale, int p_lightmap_slice_index) {
	lightmap_instance = p_lightmap_instance;
	lightmap_uv_scale = p_lightmap_uv_scale;
	lightmap_slice_index = p_lightmap_slice_index;
	_mark_dirty();
}

void RenderAngeUnified::GeometryInstanceAngeUnified::set_lightmap_capture(const Color *p_sh9) {
	if (p_sh9) {
		if (lightmap_sh == nullptr) {
			lightmap_sh = RenderAngeUnified::get_singleton()->geometry_instance_lightmap_sh.alloc();
		}
		memcpy(lightmap_sh->sh, p_sh9, sizeof(Color) * 9);
	} else if (lightmap_sh != nullptr) {
		RenderAngeUnified::get_singleton()->geometry_instance_lightmap_sh.free(lightmap_sh);
		lightmap_sh = nullptr;
	}
	_mark_dirty();
}

void RenderAngeUnified::geometry_instance_free(RenderGeometryInstance *p_geometry_instance) {
	GeometryInstanceAngeUnified *ginstance = static_cast<GeometryInstanceAngeUnified *>(p_geometry_instance);
	ERR_FAIL_NULL(ginstance);
	if (ginstance->dir_static_cascade_mask != 0) {
		ginstance->dir_static_cascade_mask = 0;
		RendererUtilities::bump_static_shadow_mutation_epoch();
	}
	if (ginstance->lightmap_sh != nullptr) {
		geometry_instance_lightmap_sh.free(ginstance->lightmap_sh);
	}
	GeometryInstanceSurfaceDataCache *surf = ginstance->surface_caches;
	while (surf) {
		GeometryInstanceSurfaceDataCache *next = surf->next;
		if (!surf->external_surface.is_empty()) {
			const Error released = RendererRD::ParticlesStorage::get_singleton()->particles_external_surface_release(surf->external_surface);
			CRASH_COND(released != OK);
		}
		geometry_instance_surface_alloc.free(surf);
		surf = next;
	}
	memdelete(ginstance->data);
	geometry_instance_alloc.free(ginstance);
}

uint32_t RenderAngeUnified::geometry_instance_get_pair_mask() {
	return ((1 << RSE::INSTANCE_LIGHT) + (1 << RSE::INSTANCE_REFLECTION_PROBE) + (1 << RSE::INSTANCE_DECAL));
}

uint32_t RenderAngeUnified::get_max_lights_total() {
	return ANGE_ZBIN_MAX_LIGHTS;
}

uint32_t RenderAngeUnified::get_max_lights_per_mesh() {
	return ANGE_ZBIN_MAX_LIGHTS;
}

bool RenderAngeUnified::GeometryInstanceAngeUnified::can_ignore_zero_emission_lights() const {
	if (dirty_list_element.in_list()) {
		return false; // Surface caches have yet to be rebuilt.
	}
	for (const GeometryInstanceSurfaceDataCache *surface = surface_caches; surface; surface = surface->next) {
		if (surface->shader->uses_custom_light || surface->shader->uses_shadow_to_opacity) {
			return false;
		}
	}
	return true;
}

void RenderAngeUnified::GeometryInstanceAngeUnified::clear_light_instances() {
	omni_light_count = 0;
	spot_light_count = 0;
	area_light_count = 0;
}

void RenderAngeUnified::GeometryInstanceAngeUnified::pair_light_instance(const RID p_light_instance, RSE::LightType light_type, uint32_t placement_idx) {
	if (placement_idx < (uint32_t)MAX_RDL_CULL) {
		RendererRD::ForwardID light_id = RendererRD::LightStorage::get_singleton()->light_instance_get_forward_id(p_light_instance);
		switch (light_type) {
			case RSE::LIGHT_OMNI:
				omni_lights[placement_idx] = light_id;
				if (placement_idx >= omni_light_count) {
					omni_light_count = placement_idx + 1;
				}
				break;
			case RSE::LIGHT_SPOT:
				spot_lights[placement_idx] = light_id;
				if (placement_idx >= spot_light_count) {
					spot_light_count = placement_idx + 1;
				}
				break;
			case RSE::LIGHT_AREA:
				area_lights[placement_idx] = light_id;
				if (placement_idx >= area_light_count) {
					area_light_count = placement_idx + 1;
				}
				break;
			default:
				break;
		}
	}
}

void RenderAngeUnified::GeometryInstanceAngeUnified::pair_reflection_probe_instances(const RID *p_reflection_probe_instances, uint32_t p_reflection_probe_instance_count) {
	reflection_probe_count = MIN(p_reflection_probe_instance_count, (uint32_t)MAX_RDL_CULL);
	for (uint32_t i = 0; i < reflection_probe_count; i++) {
		reflection_probes[i] = RendererRD::LightStorage::get_singleton()->reflection_probe_instance_get_forward_id(p_reflection_probe_instances[i]);
	}
}

void RenderAngeUnified::GeometryInstanceAngeUnified::pair_decal_instances(const RID *p_decal_instances, uint32_t p_decal_instance_count) {
	decals_count = MIN(p_decal_instance_count, (uint32_t)MAX_RDL_CULL);
	for (uint32_t i = 0; i < decals_count; i++) {
		decals[i] = RendererRD::TextureStorage::get_singleton()->decal_instance_get_forward_id(p_decal_instances[i]);
	}
}

void RenderAngeUnified::GeometryInstanceAngeUnified::set_softshadow_projector_pairing(bool p_softshadow, bool p_projector) {
	use_projector = p_projector;
	use_soft_shadow = p_softshadow;
}

bool RenderAngeUnified::GeometryInstanceAngeUnified::may_contribute_to_rsm() const {
	// A pending surface rebuild can introduce a new opaque, shaded pass.
	if (dirty_list_element.in_list()) {
		return true;
	}
	for (const GeometryInstanceSurfaceDataCache *surf = surface_caches; surf; surf = surf->next) {
		if (surf->external_surface_index == UINT32_MAX && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE) && !surf->shader->unshaded) {
			return true;
		}
	}
	return false;
}

bool RenderAngeUnified::GeometryInstanceAngeUnified::may_contribute_to_voxel() const {
	if (dirty_list_element.in_list()) {
		return true;
	}
	// PASS_MODE_VOXEL also captures unshaded opaque surfaces.
	for (const GeometryInstanceSurfaceDataCache *surf = surface_caches; surf; surf = surf->next) {
		if (surf->external_surface_index == UINT32_MAX && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
			return true;
		}
	}
	return false;
}

void RenderAngeUnified::GeometryInstanceAngeUnified::_mark_dirty() {
	shadow_revision++;
	if (dir_static_cascade_mask != 0) {
		dir_static_cascade_mask = 0;
		RendererUtilities::bump_static_shadow_mutation_epoch();
	}
	if (dirty_list_element.in_list()) {
		return;
	}
	GeometryInstanceSurfaceDataCache *surf = surface_caches;
	while (surf) {
		GeometryInstanceSurfaceDataCache *next = surf->next;
		if (!surf->external_surface.is_empty()) {
			const Error released = RendererRD::ParticlesStorage::get_singleton()->particles_external_surface_release(surf->external_surface);
			CRASH_COND(released != OK);
		}
		RenderAngeUnified::get_singleton()->geometry_instance_surface_alloc.free(surf);
		surf = next;
	}
	surface_caches = nullptr;
	RenderAngeUnified::get_singleton()->geometry_instance_dirty_list.add(&dirty_list_element);
}

void RenderAngeUnified::_update_global_pipeline_data_requirements_from_project() {
	const int msaa_2d_mode = GLOBAL_GET("rendering/anti_aliasing/quality/msaa_2d");
	const int msaa_3d_mode = GLOBAL_GET("rendering/anti_aliasing/quality/msaa_3d");
	const bool directional_shadow_16_bits = GLOBAL_GET("rendering/lights_and_shadows/directional_shadow/16_bits");
	const bool positional_shadow_16_bits = GLOBAL_GET("rendering/lights_and_shadows/positional_shadow/atlas_16_bits");
	global_pipeline_data_required.use_16_bit_shadows = directional_shadow_16_bits || positional_shadow_16_bits;
	global_pipeline_data_required.use_32_bit_shadows = !directional_shadow_16_bits || !positional_shadow_16_bits;
	global_pipeline_data_required.target_samples = RenderSceneBuffersRD::msaa_to_samples(RendererRD::TextureStorage::render_target_get_nearest_supported_msaa(RSE::ViewportMSAA(msaa_2d_mode), false));
	global_pipeline_data_required.texture_samples = RenderSceneBuffersRD::msaa_to_samples(RenderSceneBuffersRD::get_nearest_supported_msaa_3d(RSE::ViewportMSAA(msaa_3d_mode), _render_buffers_can_be_storage()));
}

void RenderAngeUnified::_update_global_pipeline_data_requirements_from_light_storage() {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	global_pipeline_data_required.use_shadow_cubemaps = light_storage->get_shadow_cubemaps_used();
	global_pipeline_data_required.use_shadow_dual_paraboloid = light_storage->get_shadow_dual_paraboloid_used();
}

void RenderAngeUnified::_geometry_instance_add_surface_with_material(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, SceneShaderAngeUnified::MaterialData *p_material, uint32_t p_material_id, uint32_t p_shader_id, RID p_mesh, RendererRD::ExternalSurfaceSelection *p_external) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	uint32_t flags = 0;

	if (p_material->shader_data->uses_sss) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SUBSURFACE_SCATTERING;
	}
	if (p_material->shader_data->uses_screen_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE;
		global_surface_data.screen_texture_used = true;
	}
	if (p_material->shader_data->uses_linear_hiz) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_LINEAR_HIZ;
	}
	if (p_material->shader_data->uses_depth_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE;
		global_surface_data.depth_texture_used = true;
	}
	if (p_material->shader_data->uses_normal_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_NORMAL_TEXTURE;
	}
	if (ginstance->data->cast_double_sided_shadows || p_material->shader_data->cull_mode == RSE::CULL_MODE_DISABLED) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS;
	}
	if (p_material->shader_data->uses_discard || p_material->shader_data->uses_alpha_clip ||
			p_material->shader_data->uses_depth_prepass_alpha ||
			p_material->shader_data->alpha_antialiasing_mode != SceneShaderAngeUnified::ShaderData::ALPHA_ANTIALIASING_OFF ||
			p_material->shader_data->writes_depth) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_LATE_ZS;
	}
	if (p_material->shader_data->stencil_enabled) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_STENCIL;
	}
	// Route opaque external particles to Subpass 2 Forward (RENDER_LIST_CUSTOM_FORWARD)
	// so they avoid G-buffer MRT attachment complexity while sharing the exact forward path.
	if (p_material->shader_data->requires_forward_pass() || (p_external && !p_material->shader_data->uses_alpha_pass())) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_CUSTOM_FORWARD;
	}

	if (p_material->shader_data->uses_alpha_pass()) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA;
		if (p_material->shader_data->uses_depth_in_alpha_pass()) {
			flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
			flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
		}
	} else {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE;
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
	}

	if (p_material->shader_data->uses_particle_trails) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_PARTICLE_TRAILS;
	}

	SceneShaderAngeUnified::MaterialData *material_shadow = nullptr;
	void *surface_shadow = nullptr;
	if (!p_external && p_material->shader_data->uses_shared_shadow_material()) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL;
		material_shadow = static_cast<SceneShaderAngeUnified::MaterialData *>(RendererRD::MaterialStorage::get_singleton()->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		RID shadow_mesh = mesh_storage->mesh_get_shadow_mesh(p_mesh);
		if (shadow_mesh.is_valid() && !mesh_storage->mesh_surface_is_external(mesh_storage->mesh_get_surface(p_mesh, p_surface))) {
			surface_shadow = mesh_storage->mesh_get_surface(shadow_mesh, p_surface);
		}
	} else {
		material_shadow = p_material;
	}

	GeometryInstanceSurfaceDataCache *sdcache = geometry_instance_surface_alloc.alloc();
	sdcache->flags = flags;
	sdcache->shader = p_material->shader_data;
	sdcache->material = p_material;
	sdcache->material_uniform_set = p_material->uniform_set;
	sdcache->surface = p_external ? p_external->geometry_source->get_retained_surface() : mesh_storage->mesh_get_surface(p_mesh, p_surface);
	sdcache->primitive = p_external ? p_external->primitive : mesh_storage->mesh_surface_get_primitive(sdcache->surface);
	sdcache->surface_index = p_surface;
	{
		const uint64_t surf_format = p_external ? p_external->surface_format : mesh_storage->mesh_surface_get_format(sdcache->surface);
		if (surf_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
			sdcache->compressed_aabb = p_external ? p_external->surface_aabb : mesh_storage->mesh_surface_get_aabb(sdcache->surface);
			sdcache->compressed_uv_scale = p_external ? p_external->surface_uv_scale : mesh_storage->mesh_surface_get_uv_scale(sdcache->surface);
		} else {
			sdcache->compressed_aabb = AABB(Vector3(0, 0, 0), Vector3(1, 1, 1));
			sdcache->compressed_uv_scale = Vector4();
		}
		sdcache->va_cache[0] = GeometryInstanceSurfaceDataCache::VertexArrayCache();
		sdcache->va_cache[1] = GeometryInstanceSurfaceDataCache::VertexArrayCache();
	}
	if (p_external) {
		sdcache->external_surface_index = p_external->flattened_surface;
		sdcache->external_surface = std::move(*p_external);
		sdcache->material_generation = sdcache->external_surface.material_generation;
	} else {
		sdcache->external_surface_index = UINT32_MAX;
		sdcache->material_generation = 0;
	}

	if (!p_external && ginstance->data->dirty_dependencies) {
		RSG::utilities->base_update_dependency(p_mesh, &ginstance->data->dependency_tracker);
	}

	sdcache->shader_shadow = material_shadow->shader_data;
	sdcache->material_uniform_set_shadow = material_shadow->uniform_set;
	sdcache->surface_shadow = surface_shadow ? surface_shadow : sdcache->surface;
	sdcache->owner = ginstance;
	sdcache->next = ginstance->surface_caches;
	ginstance->surface_caches = sdcache;

	sdcache->sort.sort_key1 = 0;
	sdcache->sort.sort_key2 = 0;
	sdcache->sort.surface_index = p_surface;
	sdcache->sort.material_id_hi = (p_material_id & 0xFF000000) >> 24;
	sdcache->sort.material_id_lo = (p_material_id & 0x00FFFFFF);
	sdcache->sort.shader_id = p_shader_id;
	sdcache->sort.geometry_id = p_mesh.get_local_index();
#ifdef ANDROID_ENABLED
	sdcache->qa_created_frame = RSG::rasterizer->get_frame_number();
#endif
	sdcache->sort.priority = p_material->priority;

#if PRELOAD_PIPELINES_ON_SURFACE_CACHE_CONSTRUCTION
	if (!p_external) {
		if (!sdcache->compilation_dirty_element.in_list()) {
			geometry_surface_compilation_dirty_list.add(&sdcache->compilation_dirty_element);
		}
		if (!sdcache->compilation_all_element.in_list()) {
			geometry_surface_compilation_all_list.add(&sdcache->compilation_all_element);
		}
	}
#endif
}

void RenderAngeUnified::_geometry_instance_add_surface_with_material_chain(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, SceneShaderAngeUnified::MaterialData *p_material, RID p_mat_src, RID p_mesh) {
	SceneShaderAngeUnified::MaterialData *material = p_material;
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();

	_geometry_instance_add_surface_with_material(ginstance, p_surface, material, p_mat_src.get_local_index(), material_storage->material_get_shader_id(p_mat_src), p_mesh);

	while (material->next_pass.is_valid()) {
		RID next_pass = material->next_pass;
		material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(next_pass, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (!material || !material->shader_data->is_valid()) {
			break;
		}
		if (ginstance->data->dirty_dependencies) {
			material_storage->material_update_dependency(next_pass, &ginstance->data->dependency_tracker);
		}
		_geometry_instance_add_surface_with_material(ginstance, p_surface, material, next_pass.get_local_index(), material_storage->material_get_shader_id(next_pass), p_mesh);
	}
}

void RenderAngeUnified::_geometry_instance_add_surface(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, RID p_material, RID p_mesh) {
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	RID m_src = ginstance->data->material_override.is_valid() ? ginstance->data->material_override : p_material;

	SceneShaderAngeUnified::MaterialData *material = nullptr;
	if (m_src.is_valid()) {
		material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(m_src, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (!material || !material->shader_data->is_valid()) {
			material = nullptr;
		}
	}
	if (material) {
		if (ginstance->data->dirty_dependencies) {
			material_storage->material_update_dependency(m_src, &ginstance->data->dependency_tracker);
		}
	} else {
		material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		m_src = scene_shader.default_material;
	}
	ERR_FAIL_NULL(material);

	_geometry_instance_add_surface_with_material_chain(ginstance, p_surface, material, m_src, p_mesh);

	if (ginstance->data->material_overlay.is_valid()) {
		m_src = ginstance->data->material_overlay;
		material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(m_src, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (material && material->shader_data->is_valid()) {
			if (ginstance->data->dirty_dependencies) {
				material_storage->material_update_dependency(m_src, &ginstance->data->dependency_tracker);
			}
			_geometry_instance_add_surface_with_material_chain(ginstance, p_surface, material, m_src, p_mesh);
		}
	}
}

void RenderAngeUnified::_geometry_instance_update(RenderGeometryInstance *p_geometry_instance) {
	_ensure_3d_resources();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();
	GeometryInstanceAngeUnified *ginstance = static_cast<GeometryInstanceAngeUnified *>(p_geometry_instance);

	ginstance->voxel_revision = ++voxel_revision;
	ginstance->shadow_revision++;
	if (ginstance->dir_static_cascade_mask != 0) {
		ginstance->dir_static_cascade_mask = 0;
		RendererUtilities::bump_static_shadow_mutation_epoch();
	}
	if (ginstance->data->dirty_dependencies) {
		ginstance->data->dependency_tracker.update_begin();
	}

	const bool scene_only_particles = ginstance->data->base_type == RSE::INSTANCE_PARTICLES && particles_storage->particles_is_external_scene_only(ginstance->data->base);
	const bool external_particles = ginstance->data->base_type == RSE::INSTANCE_PARTICLES && particles_storage->particles_is_external(ginstance->data->base);

	switch (ginstance->data->base_type) {
		case RSE::INSTANCE_MESH: {
			uint32_t surface_count = 0;
			RID mesh = ginstance->data->base;
			const RID *materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
			if (materials) {
				const RID *inst_materials = ginstance->data->surface_materials.ptr();
				uint32_t surf_mat_count = ginstance->data->surface_materials.size();
				for (uint32_t j = 0; j < surface_count; j++) {
					RID material = (j < surf_mat_count && inst_materials[j].is_valid()) ? inst_materials[j] : materials[j];
					_geometry_instance_add_surface(ginstance, j, material, mesh);
				}
			}
			ginstance->instance_count = 1;
		} break;
		case RSE::INSTANCE_MULTIMESH: {
			RID mesh = mesh_storage->multimesh_get_mesh(ginstance->data->base);
			if (mesh.is_valid()) {
				uint32_t surface_count = 0;
				const RID *materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
				if (materials) {
					for (uint32_t j = 0; j < surface_count; j++) {
						_geometry_instance_add_surface(ginstance, j, materials[j], mesh);
					}
				}
				ginstance->instance_count = mesh_storage->multimesh_get_instances_to_draw(ginstance->data->base);
			}
		} break;
		case RSE::INSTANCE_PARTICLES: {
			if (scene_only_particles) {
				ginstance->instance_count = 0;
				break;
			}
			if (external_particles) {
				const uint32_t surface_count = particles_storage->particles_external_surface_count(ginstance->data->base);
				for (uint32_t flattened = 0; flattened < surface_count; ++flattened) {
					RendererRD::ExternalSurfaceSelection selected;
					if (particles_storage->particles_external_surface_acquire(ginstance->data->base, flattened, selected) != OK) {
						continue;
					}
					RendererRD::MaterialStorage::MaterialData *material_data = nullptr;
					const Error material_error = RendererRD::MaterialStorage::get_singleton()->material_get_native_preparation_data(selected.material_selection, selected.material_generation, material_data);
					auto *material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_data);
					if (material_error != OK || !material_data || material_data->get_native_recipe_backend() != 3 || !material || !material->shader_data || !material->shader_data->is_valid() ||
							!selected.geometry_source || !selected.geometry_source->get_retained_surface()) {
						const Error released = particles_storage->particles_external_surface_release(selected);
						CRASH_COND(released != OK);
						continue;
					}
					_geometry_instance_add_surface_with_material(ginstance, selected.native_surface, material, selected.material_selection.get_local_index(), 0, selected.mesh, &selected);
				}
				ginstance->instance_count = ginstance->surface_caches ? 1 : 0;
				break;
			}
			int draw_passes = particles_storage->particles_get_draw_passes(ginstance->data->base);
			for (int j = 0; j < draw_passes; j++) {
				RID mesh = particles_storage->particles_get_draw_pass_mesh(ginstance->data->base, j);
				if (!mesh.is_valid()) {
					continue;
				}
				uint32_t surface_count = 0;
				const RID *materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
				if (materials) {
					for (uint32_t k = 0; k < surface_count; k++) {
						_geometry_instance_add_surface(ginstance, k, materials[k], mesh);
					}
				}
			}
			ginstance->instance_count = particles_storage->particles_get_amount(ginstance->data->base, ginstance->trail_steps);
		} break;
		default:
			break;
	}

	bool store_transform = true;
	ginstance->base_flags = 0;

	if (ginstance->data->base_type == RSE::INSTANCE_MULTIMESH) {
		ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH;
		if (mesh_storage->multimesh_get_transform_format(ginstance->data->base) == RSE::MULTIMESH_TRANSFORM_2D) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D;
		}
		if (mesh_storage->multimesh_uses_colors(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR;
		}
		if (mesh_storage->multimesh_uses_custom_data(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;
		}
		if (mesh_storage->multimesh_uses_indirect(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT;
		}
		ginstance->transforms_uniform_set = mesh_storage->multimesh_get_3d_uniform_set(ginstance->data->base, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
	} else if (ginstance->data->base_type == RSE::INSTANCE_PARTICLES) {
		if (scene_only_particles) {
			ginstance->transforms_uniform_set = RID();
			if (ginstance->data->dirty_dependencies) {
				particles_storage->particles_update_dependency(ginstance->data->base, &ginstance->data->dependency_tracker);
			}
		} else if (external_particles) {
			ginstance->base_flags = INSTANCE_DATA_FLAG_PARTICLES | INSTANCE_DATA_FLAG_MULTIMESH;
			ginstance->transforms_uniform_set = RID();
			store_transform = false;
			if (ginstance->data->dirty_dependencies) {
				particles_storage->particles_update_dependency(ginstance->data->base, &ginstance->data->dependency_tracker);
			}
		} else {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_PARTICLES | INSTANCE_DATA_FLAG_MULTIMESH | INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR | INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;
			ginstance->base_flags |= (ginstance->trail_steps << INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_SHIFT);
			if (!particles_storage->particles_is_using_local_coords(ginstance->data->base)) {
				store_transform = false;
			}
			if (particles_storage->particles_get_frame_counter(ginstance->data->base) == 0) {
				particles_storage->update_particles();
			}
			ginstance->transforms_uniform_set = particles_storage->particles_get_instance_buffer_uniform_set(ginstance->data->base, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
			if (ginstance->data->dirty_dependencies) {
				particles_storage->particles_update_dependency(ginstance->data->base, &ginstance->data->dependency_tracker);
			}
		}
	} else if (ginstance->data->base_type == RSE::INSTANCE_MESH) {
		if (mesh_storage->skeleton_is_valid(ginstance->data->skeleton)) {
			ginstance->transforms_uniform_set = mesh_storage->skeleton_get_3d_uniform_set(ginstance->data->skeleton, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
			if (ginstance->data->dirty_dependencies) {
				mesh_storage->skeleton_update_dependency(ginstance->data->skeleton, &ginstance->data->dependency_tracker);
			}
		} else {
			ginstance->transforms_uniform_set = RID();
		}
	}

	ginstance->store_transform_cache = store_transform;
	if (ginstance->data->dirty_dependencies) {
		ginstance->data->dependency_tracker.update_end();
		ginstance->data->dirty_dependencies = false;
	}
	ginstance->dirty_list_element.remove_from_list();
}

static RD::FramebufferFormatID _get_ange_main_multipass_fb_format_for_pipeline(RD::DataFormat p_color_format, uint32_t p_view_count) {
	// Keep SAMPLING_BIT off GBuf0/1/2 so Metal promotes them to MTL::StorageModeMemoryless
	// and fuses all 5 TBDR subpasses inside a single hardware RenderCommandEncoder!
	const uint32_t gbuf_transient_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_TRANSIENT_BIT;
	const uint32_t gbuf_depth_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;

	Vector<RD::AttachmentFormat> attachments;
	RD::AttachmentFormat att;

	att.format = p_color_format;
	att.usage_flags = RenderSceneBuffersRD::get_color_usage_bits(false, false, false);
	attachments.push_back(att); // 0

	att.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	att.usage_flags = gbuf_transient_usage;
	attachments.push_back(att); // 1

	att.format = RD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32;
	att.usage_flags = gbuf_transient_usage;
	attachments.push_back(att); // 2

	att.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	att.usage_flags = gbuf_transient_usage;
	attachments.push_back(att); // 3

	const bool hw_depth_input = SceneShaderAngeUnified::use_hw_depth_input();
	if (!hw_depth_input) {
		att.format = RD::DATA_FORMAT_R32_SFLOAT;
		att.usage_flags = gbuf_depth_usage;
		attachments.push_back(att); // 4
	}

	const int depth_att = attachments.size();
	att.format = RenderSceneBuffersRD::get_depth_format(false, false, false);
	att.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, false, false);
	attachments.push_back(att);

	Vector<RD::FramebufferPass> passes;
	RD::FramebufferPass p0;
	p0.color_attachments = { 0, 1, 2, 3 };
	if (!hw_depth_input) {
		p0.color_attachments.push_back(4);
	}
	p0.depth_attachment = depth_att;
	passes.push_back(p0);

	RD::FramebufferPass p1;
	p1.input_attachments = { 1, 2, 3, 4 };
	p1.color_attachments = { 0 };
	p1.depth_attachment = depth_att;
	passes.push_back(p1);

	RD::FramebufferPass p2;
	p2.color_attachments = { 0 };
	p2.depth_attachment = depth_att;
	passes.push_back(p2);

	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, passes, p_view_count);
}

static RD::FramebufferFormatID _get_ange_single_forward_fb_format_for_pipeline(RD::DataFormat p_color_format, RD::TextureSamples p_samples, uint32_t p_view_count) {
	const bool msaa = p_samples > RD::TEXTURE_SAMPLES_1;
	Vector<RD::AttachmentFormat> attachments;
	RD::AttachmentFormat att;
	att.samples = p_samples;
	att.format = p_color_format;
	att.usage_flags = RenderSceneBuffersRD::get_color_usage_bits(false, msaa, false);
	attachments.push_back(att);

	att.format = RenderSceneBuffersRD::get_depth_format(false, msaa, false);
	att.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, msaa, false);
	attachments.push_back(att);

	if (msaa) {
		att.samples = RD::TEXTURE_SAMPLES_1;
		att.format = p_color_format;
		att.usage_flags = RenderSceneBuffersRD::get_color_usage_bits(true, false, false);
		attachments.push_back(att);
	}

	Vector<RD::FramebufferPass> passes;
	RD::FramebufferPass pass;
	pass.color_attachments.push_back(0);
	pass.depth_attachment = 1;
	if (msaa) {
		pass.resolve_attachments.push_back(2);
	}
	passes.push_back(pass);

	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, passes, p_view_count);
}

Error RenderAngeUnified::_spatial_prewarm_request(const Dictionary &p_request, bool &r_shader_ready, bool &r_pipeline_ready, bool &r_observed_layout) {
	using ShaderData = SceneShaderAngeUnified::ShaderData;
	using MaterialStorage = RendererRD::MaterialStorage;
	MaterialStorage *materials = MaterialStorage::get_singleton();
	RendererRD::MeshStorage *meshes = RendererRD::MeshStorage::get_singleton();

	// Refuse object-to-RID coercion on the rendering thread.
	for (const StringName &field : { SNAME("material"), SNAME("shader"), SNAME("mesh"), SNAME("viewport") }) {
		const Variant *value = p_request.getptr(field);
		if (value && value->get_type() != Variant::RID) {
			return ERR_INVALID_PARAMETER;
		}
	}
	if (const Variant *index = p_request.getptr(SNAME("surface")); index && index->get_type() != Variant::INT) {
		return ERR_INVALID_PARAMETER;
	}

	// Re-resolve on every poll. A material can change shader and a shader may
	// keep its version RID across edits. set_code() invalidates native_features_version
	// before parsing and clears the PSO map before installing the new code.
	const RID material = p_request.get(SNAME("material"), RID());
	ShaderData *shader = nullptr;
	bool after_dof = false;
	if (material.is_valid()) {
		auto *data = static_cast<SceneShaderAngeUnified::MaterialData *>(materials->material_get_data(material, MaterialStorage::SHADER_TYPE_3D));
		if (data) {
			shader = data->shader_data;
			after_dof = data->postfx_translucency_stage == 2 && shader && !shader->uses_screen_texture &&
					shader->blend_mode != ShaderData::BLEND_MODE_MUL && shader->blend_mode != ShaderData::BLEND_MODE_SUB;
		}
	} else {
		const RID shader_rid = p_request.get(SNAME("shader"), RID());
		if (shader_rid.is_valid()) {
			shader = static_cast<ShaderData *>(materials->shader_get_data(shader_rid, MaterialStorage::SHADER_TYPE_3D));
		}
	}
	if (!shader || shader->version.is_null() || shader->native_features_version != shader->version) {
		return ERR_INVALID_DATA;
	}

	const RID mesh = p_request.get(SNAME("mesh"), RID());
	void *surface = nullptr;
	if (mesh.is_valid()) {
		const int64_t index = p_request.get(SNAME("surface"), 0);
		if (!meshes->owns_mesh(mesh) || index < 0 || index >= meshes->mesh_get_surface_count(mesh)) {
			return ERR_INVALID_PARAMETER;
		}
		surface = meshes->mesh_get_surface(mesh, uint32_t(index));
		if (!surface || meshes->mesh_surface_is_external(surface)) {
			return ERR_UNAVAILABLE; // External particle layouts have a separate preparation path.
		}
	}

	const RID viewport_rid = p_request.get(SNAME("viewport"), RID());
	const RendererViewport::Viewport *viewport = nullptr;
	Ref<RenderSceneBuffersRD> rb;
	SpatialView view;
	if (viewport_rid.is_valid()) {
		viewport = RSG::viewport->viewport_owner.get_or_null(viewport_rid);
		if (!viewport) {
			return ERR_INVALID_PARAMETER;
		}
		rb = viewport->render_buffers;
		if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_ANGE_UNIFIED)) {
			Ref<RenderBufferDataAngeUnified> data = rb->get_custom_data(RB_SCOPE_ANGE_UNIFIED);
			if (data.is_valid() && data->spatial_view.scenario == viewport->scenario) {
				view = data->spatial_view;
			}
		}
	}

	const RSE::ViewportMSAA msaa = rb.is_valid() ? rb->get_msaa_3d() : (viewport ? viewport->msaa_3d : RSE::VIEWPORT_MSAA_DISABLED);
	const uint32_t views = rb.is_valid() ? rb->get_view_count() : (viewport ? viewport->view_count : 1u);
	const bool alpha = after_dof || shader->uses_alpha_pass();
	const bool gbuffer = !alpha && msaa == RSE::VIEWPORT_MSAA_DISABLED && !shader->requires_forward_pass() && !(view.defer_fog && shader->uses_inline_fog);
	SpatialPassLayout layout = gbuffer ? view.gbuffer : (alpha ? view.alpha : view.forward);
	const bool observed = layout.format != RD::INVALID_FORMAT_ID;
	const bool defer_fog = observed && !alpha && view.defer_fog;
	const auto version = after_dof
			? (views > 1 ? SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY_MULTIVIEW : SceneShaderAngeUnified::SHADER_VERSION_SEPARATE_TRANSLUCENCY)
			: _spatial_shader_version(gbuffer, views > 1, defer_fog, false, layout.reactive);

	// is_valid(), get_shader_variant() and get_vertex_input_mask() can join a
	// running worker. Only harvest finished groups and read the validated RID.
#ifdef ANDROID_ENABLED
	shader->qa_warmup_state |= 1u | (observed ? 2u : 0u) | (surface ? 4u : 0u) | (alpha ? 8u : 0u);
#endif
	shader->kick_shader_variant(version, false);
	shader->poll_completed_shader_groups();
	RID native_shader;
	uint64_t input_mask = 0;
	const Error status = shader->get_native_shader_if_ready(version, false, false, false, native_shader, input_mask);
	if (status != OK) {
		return status;
	}
	r_shader_ready = true;
#ifdef ANDROID_ENABLED
	shader->qa_warmup_state |= 16u;
#endif
	// Keep first-view compilation clear of speculative work. Only the
	// background queue may submit an unpaired alpha PSO, using an observed
	// pass. The culled draw still looks up its exact key for every pairing.
	bool background_alpha = false;
#ifdef ANDROID_ENABLED
	const Variant *background = p_request.getptr(SNAME("background"));
	background_alpha = alpha && background && background->get_type() == Variant::BOOL && bool(*background);
#endif
	if (!surface || shader->single_layer_water || after_dof || (!gbuffer && !background_alpha)) {
		return OK;
	}

	if (!observed) {
		// Only the shader is known. The culled draw list will supply the actual
		// framebuffer, vertex layout, pairing, subpass and specialization.
		return OK;
	}

	ShaderData::PipelineKey key = {};
	_set_spatial_target(key, layout.format, layout.subpass, viewport && viewport->debug_draw == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, false);
	key.version = version;
	key.primitive_type = meshes->mesh_surface_get_primitive(surface);
	const bool mirrored = bool(p_request.get(SNAME("mirrored"), false)) != view.reverse_cull;
	key.cull_mode = shader->get_cull_mode_from_cull_variant(mirrored ? ShaderData::CULL_VARIANT_REVERSED : ShaderData::CULL_VARIANT_NORMAL);
	key.forward_features = _spatial_view_features(view.features, gbuffer, false);
	if (key.forward_features & SceneShaderAngeUnified::FWD_CAMERA_WATER) {
		key.forward_features |= view.features & SceneShaderAngeUnified::FWD_WATER_SHAFTS_PRECOMPUTED;
	}

	auto &spec = key.shader_specialization;
	spec = view.specialization;
	if (gbuffer) {
		_specialize_gbuffer(spec);
		if (shader->unshaded && !defer_fog && spec.use_fog_sun_scatter) {
			spec.directional_lights = view.specialization.directional_lights;
		}
	} else {
		// Match a normal transparent draw with no instance pairings. Keep
		// directional lighting, fog and all other view specialization.
		spec.use_light_projector = false;
		spec.use_light_soft_shadows = false;
		spec.omni_lights = 0;
		spec.spot_lights = 0;
		spec.area_lights = 0;
		spec.reflection_probes = 0;
		spec.decals = false;
	}
	spec.multimesh = bool(p_request.get(SNAME("multimesh"), false));
	spec.multimesh_format_2d = spec.multimesh && bool(p_request.get(SNAME("multimesh_2d"), false));
	spec.multimesh_has_color = spec.multimesh && bool(p_request.get(SNAME("multimesh_color"), false));
	spec.multimesh_has_custom_data = spec.multimesh && bool(p_request.get(SNAME("multimesh_custom_data"), false));
	const bool instanced = !spec.multimesh && meshes->mesh_needs_instance(mesh, bool(p_request.get(SNAME("skinned"), false)));
	key.vertex_format_id = meshes->mesh_surface_get_vertex_format(surface, input_mask, instanced, false, shader->uses_point_size && scene_shader.emulate_point_size);
	if (key.vertex_format_id == RD::INVALID_FORMAT_ID) {
		return ERR_INVALID_DATA;
	}
#ifdef ANDROID_ENABLED
	shader->qa_warmup_state |= 32u | (background_alpha ? 64u : 0u);
	if (background_alpha && (!shader->qa_offer_frame || shader->qa_last_offer != key.hash())) {
		shader->qa_last_offer = key.hash();
		shader->qa_offer_frame = RSG::rasterizer->get_frame_number();
		shader->qa_ready_frame = 0;
	}
#endif
	const Error pipeline = shader->pipeline_hash_map.request_pipeline(key, RSE::PIPELINE_SOURCE_SURFACE);
#ifdef ANDROID_ENABLED
	if (background_alpha && pipeline == OK) {
		shader->qa_warmup_state |= 128u;
		if (!shader->qa_ready_frame) {
			shader->qa_ready_frame = RSG::rasterizer->get_frame_number();
		}
	}
#endif
	r_pipeline_ready = pipeline == OK;
	r_observed_layout = observed;
	return pipeline;
}

Dictionary RenderAngeUnified::spatial_prewarm_step(const Array &p_requests) {
	RD *rd = RD::get_singleton();
	const bool authorized = rd && rd->native_immutable_is_render_thread() && get_singleton() == this;
	int ready = 0;
	int pending = 0;
	int shader_ready = 0;
	int pipeline_ready = 0;
	int observed_layout = 0;
	for (const Variant &request : p_requests) {
		if (!authorized || request.get_type() != Variant::DICTIONARY) {
			continue;
		}
		bool has_shader = false;
		bool has_pipeline = false;
		bool observed = false;
		const Error result = _spatial_prewarm_request(request, has_shader, has_pipeline, observed);
		ready += result == OK;
		pending += result == ERR_BUSY;
		shader_ready += has_shader;
		pipeline_ready += has_pipeline;
		observed_layout += has_pipeline && observed;
	}
	Dictionary result;
	result["total"] = p_requests.size();
	result["ready"] = ready;
	result["pending"] = pending;
	result["failed"] = p_requests.size() - ready - pending;
	result["shader_ready"] = shader_ready;
	result["pipeline_ready"] = pipeline_ready;
	result["observed_layout"] = observed_layout;
	result["predicted_layout"] = pipeline_ready - observed_layout;
	return result;
}

static RD::FramebufferFormatID _get_ange_reflection_probe_fb_format(bool p_storage) {
	Vector<RD::AttachmentFormat> attachments;
	RD::AttachmentFormat att;
	att.format = RendererRD::LightStorage::get_reflection_probe_color_format();
	att.usage_flags = RendererRD::LightStorage::get_reflection_probe_color_usage_bits(p_storage);
	attachments.push_back(att);
	att.format = RendererRD::LightStorage::get_reflection_probe_depth_format();
	att.usage_flags = RendererRD::LightStorage::get_reflection_probe_depth_usage_bits();
	attachments.push_back(att);
	return RD::get_singleton()->framebuffer_format_create(attachments);
}

static RD::FramebufferFormatID _get_ange_shadow_atlas_fb_format(bool p_use_16_bits) {
	Vector<RD::AttachmentFormat> attachments;
	RD::AttachmentFormat att;
	att.format = RendererRD::LightStorage::get_shadow_atlas_depth_format(p_use_16_bits);
	att.usage_flags = RendererRD::LightStorage::get_shadow_atlas_depth_usage_bits() |
			RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	attachments.push_back(att);
	return RD::get_singleton()->framebuffer_format_create(attachments);
}

void RenderAngeUnified::_mesh_compile_pipeline_for_surface(SceneShaderAngeUnified::ShaderData *p_shader, void *p_mesh_surface, bool p_instanced_surface, RSE::PipelineSource p_source, SceneShaderAngeUnified::ShaderData::PipelineKey &r_pipeline_key, Vector<ShaderPipelinePair> *r_pipeline_pairs) {
	if (disable_ubershaders) {
		return;
	}
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	r_pipeline_key.indexed144 = mesh_storage->mesh_surface_is_external(p_mesh_surface);
	uint64_t input_mask = p_shader->get_vertex_input_mask(r_pipeline_key.version, true, r_pipeline_key.indexed144);
	bool emulate_point_size = p_shader->uses_point_size && scene_shader.emulate_point_size;
	r_pipeline_key.vertex_format_id = mesh_storage->mesh_surface_get_vertex_format(p_mesh_surface, input_mask, p_instanced_surface, false, emulate_point_size);
	r_pipeline_key.ubershader = true;
	p_shader->pipeline_hash_map.compile_pipeline(r_pipeline_key, r_pipeline_key.hash(), p_source, r_pipeline_key.ubershader);

	if (r_pipeline_pairs != nullptr) {
		r_pipeline_pairs->push_back({ p_shader, r_pipeline_key });
	}
}

void RenderAngeUnified::_mesh_compile_pipelines_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, RSE::PipelineSource p_source, Vector<ShaderPipelinePair> *r_pipeline_pairs) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	bool octmap_use_storage = !copy_effects->get_raster_effects().has_flag(RendererRD::CopyEffects::RASTER_EFFECT_OCTMAP);

	SceneShaderAngeUnified::ShaderData::PipelineKey pipeline_key;
	pipeline_key.cull_mode = RD::POLYGON_CULL_DISABLED;
	pipeline_key.primitive_type = mesh_storage->mesh_surface_get_primitive(p_surface.mesh_surface);
	pipeline_key.wireframe = false;

	const RD::DataFormat color_fmt = _render_buffers_get_preferred_color_format();
	const RD::FramebufferFormatID main_mp_fmt = _get_ange_main_multipass_fb_format_for_pipeline(color_fmt, 1);

	if (p_surface.uses_opaque && !p_surface.uses_custom_forward) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_GBUFFER_PASS;
		pipeline_key.framebuffer_format_id = main_mp_fmt;
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_surface.uses_custom_forward || p_surface.uses_transparent || p_surface.can_use_lightmap) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_COLOR_PASS;
		pipeline_key.framebuffer_format_id = main_mp_fmt;
		pipeline_key.render_pass = 2;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

		pipeline_key.framebuffer_format_id = _get_ange_single_forward_fb_format_for_pipeline(color_fmt, RD::TextureSamples(p_global.texture_samples), 1);
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_global.use_reflection_probes) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_COLOR_PASS;
		pipeline_key.framebuffer_format_id = _get_ange_reflection_probe_fb_format(octmap_use_storage);
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_surface.uses_opaque && world_voxels.get_framebuffer().is_valid()) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_VOXEL_PASS;
		pipeline_key.framebuffer_format_id = RD::get_singleton()->framebuffer_get_format(world_voxels.get_framebuffer());
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (!p_surface.uses_depth) {
		return;
	}

	// Directional D32_SFLOAT PSSM shadow pipeline:
	pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS;
	pipeline_key.framebuffer_format_id = _get_ange_shadow_atlas_fb_format(false);
	pipeline_key.render_pass = 0;
	_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.mesh_surface_shadow, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

	// RSM 2-MRT GI capture pipeline:
	if (p_surface.uses_opaque && !p_surface.shader->unshaded && hybrid_gi.get_rsm_framebuffer().is_valid()) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_RSM_PASS;
		pipeline_key.framebuffer_format_id = RD::get_singleton()->framebuffer_get_format(hybrid_gi.get_rsm_framebuffer());
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.mesh_surface, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	// Local light shadow atlas pipelines:
	const uint32_t use_16_start = p_global.use_32_bit_shadows ? 0 : 1;
	const uint32_t use_16_iters = p_global.use_16_bit_shadows ? 2 : 1;
	for (uint32_t u16 = use_16_start; u16 < use_16_iters; u16++) {
		pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS;
		pipeline_key.framebuffer_format_id = _get_ange_shadow_atlas_fb_format(u16);
		pipeline_key.render_pass = 0;
		_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.mesh_surface_shadow, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

		if (p_global.use_shadow_dual_paraboloid) {
			pipeline_key.version = SceneShaderAngeUnified::SHADER_VERSION_SHADOW_PASS_DP;
			_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.mesh_surface_shadow, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
		}
	}
}

void RenderAngeUnified::_mesh_generate_all_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache, const GlobalPipelineData &p_global) {
	bool uses_alpha = (p_surface_cache->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) != 0;
	SurfacePipelineData surface;
	surface.mesh_surface = p_surface_cache->surface;
	surface.mesh_surface_shadow = p_surface_cache->surface_shadow;
	surface.shader = p_surface_cache->shader;
	surface.shader_shadow = p_surface_cache->shader_shadow;
	surface.instanced = p_surface_cache->owner->mesh_instance.is_valid();
	surface.uses_opaque = !uses_alpha;
	surface.uses_custom_forward = (p_surface_cache->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_CUSTOM_FORWARD) != 0;
	surface.uses_transparent = uses_alpha;
	surface.uses_depth = (p_surface_cache->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE | GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW)) != 0;
	surface.can_use_lightmap = p_surface_cache->owner->lightmap_instance.is_valid() || p_surface_cache->owner->lightmap_sh;
	_mesh_compile_pipelines_for_surface(surface, p_global, RSE::PIPELINE_SOURCE_SURFACE);
}

void RenderAngeUnified::mesh_generate_pipelines(RID p_mesh, bool p_background_compilation) {
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RID shadow_mesh = mesh_storage->mesh_get_shadow_mesh(p_mesh);
	uint32_t surface_count = 0;
	const RID *materials = mesh_storage->mesh_get_surface_count_and_materials(p_mesh, surface_count);
	Vector<ShaderPipelinePair> pipeline_pairs;

	for (uint32_t i = 0; i < surface_count; i++) {
		if (materials[i].is_null()) {
			continue;
		}
		void *mesh_surface = mesh_storage->mesh_get_surface(p_mesh, i);
		void *mesh_surface_shadow = mesh_surface;
		SceneShaderAngeUnified::MaterialData *material = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(materials[i], RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (material == nullptr || !material->shader_data->is_valid()) {
			continue;
		}

		SceneShaderAngeUnified::ShaderData *shader = material->shader_data;
		SceneShaderAngeUnified::ShaderData *shader_shadow = shader;
		if (shader->uses_shared_shadow_material()) {
			scene_shader.ensure_default_material();
			SceneShaderAngeUnified::MaterialData *mat_sh = static_cast<SceneShaderAngeUnified::MaterialData *>(material_storage->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
			if (mat_sh != nullptr) {
				shader_shadow = mat_sh->shader_data;
				if (shadow_mesh.is_valid() && !mesh_storage->mesh_surface_is_external(mesh_surface)) {
					mesh_surface_shadow = mesh_storage->mesh_get_surface(shadow_mesh, i);
				}
			}
		}

		SurfacePipelineData surface;
		surface.mesh_surface = mesh_surface;
		surface.mesh_surface_shadow = mesh_surface_shadow;
		surface.shader = shader;
		surface.shader_shadow = shader_shadow;
		surface.instanced = mesh_storage->mesh_needs_instance(p_mesh, true);
		surface.uses_opaque = !shader->uses_alpha_pass();
		surface.uses_custom_forward = shader->requires_forward_pass();
		surface.uses_transparent = shader->uses_alpha_pass();
		surface.uses_depth = surface.uses_opaque || (surface.uses_transparent && shader->uses_depth_in_alpha_pass());
		surface.can_use_lightmap = mesh_storage->mesh_surface_get_format(mesh_surface) & RSE::ARRAY_FORMAT_TEX_UV2;
		_mesh_compile_pipelines_for_surface(surface, global_pipeline_data_required, RSE::PIPELINE_SOURCE_MESH, &pipeline_pairs);
	}

	if (!p_background_compilation && !pipeline_pairs.is_empty()) {
		for (ShaderPipelinePair pair : pipeline_pairs) {
			pair.first->pipeline_hash_map.wait_for_pipeline(pair.second.hash());
		}
	}
}

uint32_t RenderAngeUnified::get_pipeline_compilations(RSE::PipelineSource p_source) {
	return scene_shader.get_pipeline_compilations(p_source);
}

void RenderAngeUnified::_update_dirty_geometry_instances() {
	while (geometry_instance_dirty_list.first()) {
		_geometry_instance_update(geometry_instance_dirty_list.first()->self());
	}
	_update_dirty_geometry_pipelines();
}

void RenderAngeUnified::_update_dirty_geometry_pipelines() {
	if (global_pipeline_data_required.key != global_pipeline_data_compiled.key) {
		SelfList<GeometryInstanceSurfaceDataCache> *list = geometry_surface_compilation_all_list.first();
		while (list != nullptr) {
			GeometryInstanceSurfaceDataCache *sc = list->self();
			_mesh_generate_all_pipelines_for_surface_cache(sc, global_pipeline_data_required);
			if (sc->compilation_dirty_element.in_list()) {
				geometry_surface_compilation_dirty_list.remove(&sc->compilation_dirty_element);
			}
			list = list->next();
		}
		global_pipeline_data_compiled.key = global_pipeline_data_required.key;
	} else {
		while (geometry_surface_compilation_dirty_list.first() != nullptr) {
			GeometryInstanceSurfaceDataCache *sc = geometry_surface_compilation_dirty_list.first()->self();
			_mesh_generate_all_pipelines_for_surface_cache(sc, global_pipeline_data_compiled);
			sc->compilation_dirty_element.remove_from_list();
		}
	}
}

void RenderAngeUnified::_geometry_instance_dependency_changed(Dependency::DependencyChangedNotification p_notification, DependencyTracker *p_tracker) {
	switch (p_notification) {
		case Dependency::DEPENDENCY_CHANGED_MATERIAL:
		case Dependency::DEPENDENCY_CHANGED_MESH:
		case Dependency::DEPENDENCY_CHANGED_PARTICLES:
		case Dependency::DEPENDENCY_CHANGED_MULTIMESH:
		case Dependency::DEPENDENCY_CHANGED_SKELETON_DATA: {
			static_cast<RenderGeometryInstance *>(p_tracker->userdata)->_mark_dirty();
			static_cast<GeometryInstanceAngeUnified *>(p_tracker->userdata)->data->dirty_dependencies = true;
		} break;
		case Dependency::DEPENDENCY_CHANGED_MULTIMESH_VISIBLE_INSTANCES: {
			GeometryInstanceAngeUnified *gi = static_cast<GeometryInstanceAngeUnified *>(p_tracker->userdata);
			if (gi->data->base_type == RSE::INSTANCE_MULTIMESH) {
				gi->instance_count = RendererRD::MeshStorage::get_singleton()->multimesh_get_instances_to_draw(gi->data->base);
			}
		} break;
		default:
			break;
	}
}

void RenderAngeUnified::_geometry_instance_dependency_deleted(const RID &p_dependency, DependencyTracker *p_tracker) {
	static_cast<RenderGeometryInstance *>(p_tracker->userdata)->_mark_dirty();
	static_cast<GeometryInstanceAngeUnified *>(p_tracker->userdata)->data->dirty_dependencies = true;
}
