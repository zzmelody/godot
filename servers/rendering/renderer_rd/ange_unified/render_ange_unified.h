/**************************************************************************/
/*  render_ange_unified.h                                                 */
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

#include "core/templates/hash_set.h"
#include "core/templates/paged_allocator.h"
#include "servers/rendering/multi_uma_buffer.h"
#include "servers/rendering/renderer_rd/ange_unified/ange_gpu_driver_quirks.h"
#include "servers/rendering/renderer_rd/ange_unified/ange_unified_types.h"
#include "servers/rendering/renderer_rd/ange_unified/half_res_local_fog.h"
#include "servers/rendering/renderer_rd/ange_unified/kulla_conty_lut.h"
#include "servers/rendering/renderer_rd/ange_unified/near_volumetric_fog.h"
#include "servers/rendering/renderer_rd/ange_unified/realtime_hybrid_gi.h"
#include "servers/rendering/renderer_rd/ange_unified/scene_shader_ange_unified.h"
#include "servers/rendering/renderer_rd/ange_unified/screen_volumetric_cloud.h"
#include "servers/rendering/renderer_rd/ange_unified/water_fft.h"
#include "servers/rendering/renderer_rd/ange_unified/water_projected_area.h"
#include "servers/rendering/renderer_rd/ange_unified/water_rt_reflections.h"
#include "servers/rendering/renderer_rd/ange_unified/water_textures_lut.h"
#include "servers/rendering/renderer_rd/ange_unified/world_volumetric_shafts.h"
#include "servers/rendering/renderer_rd/ange_unified/world_voxel_gi.h"
#include "servers/rendering/renderer_rd/ange_unified/zbin_light_grid.h"
#include "servers/rendering/renderer_rd/environment/aerial_perspective.h"
#include "servers/rendering/renderer_rd/environment/mobile_fog.h"
#include "servers/rendering/renderer_rd/native_material_recipe_roster.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shaders/ange_unified/directional_shadow_minmax.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/ange_unified/sdsm_reduce.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/ange_unified/shadow_minmax.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/ange_unified/tile_lighting_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/external_output_packet.h"
#include "servers/rendering/storage/water_budget_view.h"

#define RB_SCOPE_ANGE_UNIFIED SNAME("ange_unified")

namespace RendererRD {
class ParticlesMeshLightSortRD;
class ParticlesCollisionSceneRD;
} // namespace RendererRD

namespace RendererSceneRenderImplementation {

class RenderAngeUnified : public RendererSceneRenderRD {
	friend SceneShaderAngeUnified;

protected:
	struct GeometryInstanceSurfaceDataCache;

private:
	static RenderAngeUnified *singleton;
	const RenderDataRD *active_render_data = nullptr;

	enum {
		SCENE_UNIFORM_SET = 0,
		RENDER_PASS_UNIFORM_SET = 1,
		TRANSFORMS_UNIFORM_SET = 2,
		MATERIAL_UNIFORM_SET = 3,
	};

	enum {
		MAX_LIGHTMAPS = 8,
		MAX_RDL_CULL = 8,
		INSTANCE_DATA_BUFFER_MIN_SIZE = 4096
	};

	enum RenderListType {
		RENDER_LIST_OPAQUE, // Subpass 0: 96-bit G-Buffer (Opaque & Cutout Foliage/Grass/RVT Terrain)
		RENDER_LIST_CUSTOM_FORWARD, // Subpass 2: Forward Escape-Hatch (custom light() / toon / lightmap)
		RENDER_LIST_ALPHA, // Subpass 2 (or post-backbuffer copy): Sorted Transparents
		RENDER_LIST_ALPHA_AFTER_DOF, // Separate Translucency bucket (composited post-DoF / post-TSR)
		RENDER_LIST_SECONDARY, // PVSC virtual shadow slices, RSM, local light shadows, material baking
		RENDER_LIST_MAX
	};

	static constexpr uint32_t instance_buffer_min_elements(RenderListType p_list) {
#if defined(IOS_ENABLED) || defined(ANDROID_ENABLED)
		return p_list == RENDER_LIST_OPAQUE ? 1024u : 512u;
#else
		return p_list == RENDER_LIST_OPAQUE ? uint32_t(INSTANCE_DATA_BUFFER_MIN_SIZE) : 512u;
#endif
	}

	SceneShaderAngeUnified scene_shader;
	TileLightingPassShaderRD tile_lighting_shader;
	RID tile_lighting_version;
	String tile_lighting_base_defines;
	bool tile_lighting_shader_initialized = false;
	bool resources_3d_initialized = false;

	// Matches the tile lighting shader's view feature specialization.
	enum TileViewFeature : uint32_t {
		TILE_DIRECTIONAL_SHADOWS = 1u << 0,
		TILE_AREA_TEXTURE = 1u << 1,
		TILE_WORLD_REFLECTIONS = 1u << 2,
		TILE_NATIVE_HEIGHT_FOG = 1u << 3,
		TILE_DIRECTIONAL_LIGHT_SIZE = 1u << 4,
		TILE_HAS_FOLIAGE = 1u << 5,
		TILE_CONTACT_SHADOWS = 1u << 6,
		TILE_CAPSULE_AO = 1u << 7,
		TILE_EARLY_STENCIL = 1u << 8,
		TILE_HAS_CLEARCOAT = 1u << 9,
		TILE_HAS_CHARACTER = 1u << 10,
		TILE_AERIAL_PERSPECTIVE = 1u << 11,
		TILE_SDSM_ACTIVE = 1u << 12,
		TILE_WORLD_GI = 1u << 13,
		TILE_VOXEL_LOBE_C0 = 1u << 14,
		TILE_SCREEN_GI = 1u << 15,
		TILE_SKY_CAPTURE_BLEND = 1u << 16,
		TILE_NO_DEBUG_DISABLED = 1u << 17,
		TILE_WORKING_ACESCG = 1u << 27,
		TILE_OMNI_SHADOWS = 1u << 28,
		TILE_SPOT_SHADOWS = 1u << 29,
		TILE_CHECK_RECEIVER_MASK = 1u << 30,
		TILE_DIR_SHADOW_MINMAX = 1u << 31,
		TILE_CAMERA_WATER = 1u << 18,
		TILE_WATER_RECEIVER = 1u << 19,
		TILE_WATER_WAVE_FIELD = 1u << 20,
		TILE_WATER_CAUSTIC_CHROMA = 1u << 21,
		TILE_PUNCTUAL_SHADOWS = 1u << 22,
		TILE_WATER_SHAFTS_PRECOMPUTED = 1u << 23,
		TILE_CAMERA_WATER_SUBMERGED = 1u << 24,
		TILE_ORTHO_CAMERA = 1u << 25,
		TILE_FOG_DEBUG = 1u << 26,
	};

	struct TileLightFeatures {
		uint32_t types = 0;
		bool has_negative_light = false;
		uint32_t visible_types = 0;
		uint32_t tile_types = 0;
		bool punctual_shadows = false;
		bool directional_size = false;
		bool projector = false;
		bool area_shadows = false;
		bool area_texture = false;
		bool has_light_size = false;
		bool has_directional_shadows = false;
		bool has_local_light_size = false;
		bool has_omni_shadows = false;
		bool has_spot_shadows = false;
		bool check_receiver_mask = false;
	};

	// Compile-time ShaderRD variant bits for tile_lighting_pass.glsl.
	// Keeps each specialized variant well below mobile Vulkan shader compiler complexity cliffs
	// while lazily compiling only combinations observed at runtime.
	enum TileShaderVariantBit : uint32_t {
		TILE_SHADER_AREA_LIGHTS = 1u << 0,
		TILE_SHADER_NATIVE_FOG = 1u << 1,
		TILE_SHADER_WORLD_REFLECTIONS = 1u << 2,
		TILE_SHADER_EXTENDED_SHADING = 1u << 3,
		TILE_SHADER_MULTIVIEW = 1u << 4,
		TILE_SHADER_COMPACT_NORMAL = 1u << 5,
		TILE_SHADER_BASE_FIRST = 1u << 6,
		TILE_SHADER_LOCAL_FIRST = TILE_SHADER_BASE_FIRST + 16,
		TILE_SHADER_LOCAL_MRT_FIRST = TILE_SHADER_LOCAL_FIRST + 4,
		TILE_SHADER_SHARP_FIRST = TILE_SHADER_LOCAL_MRT_FIRST + 4,
		TILE_SHADER_SHARP_MRT_FIRST = TILE_SHADER_SHARP_FIRST + 4,
		TILE_SHADER_INDIRECT_FIRST = TILE_SHADER_SHARP_MRT_FIRST + 4,
		TILE_SHADER_INDIRECT_MRT_FIRST = TILE_SHADER_INDIRECT_FIRST + 6,
		TILE_SHADER_DIR_FIRST = TILE_SHADER_INDIRECT_MRT_FIRST + 6,
		TILE_SHADER_DIR_MRT_FIRST = TILE_SHADER_DIR_FIRST + 2,
		TILE_SHADER_FOG = TILE_SHADER_DIR_MRT_FIRST + 2,
		TILE_SHADER_FOG_COMPOSE = TILE_SHADER_FOG + 1,
		TILE_SHADER_FOG_WATER_COMPOSE = TILE_SHADER_FOG_COMPOSE + 1,
		TILE_SHADER_VARIANT_MAX = TILE_SHADER_FOG_WATER_COMPOSE + 1,
	};

	enum TileFogSubpassMode : uint32_t {
		TILE_FOG_SUBPASS_NONE = 0u,
		TILE_FOG_SUBPASS_DUAL_SRC = 1u,
		TILE_FOG_SUBPASS_METAL_FBFETCH = 2u,
		TILE_FOG_SUBPASS_TRANSIENT_LIT = 3u,
	};

	// Pack only the features compiled into each single-view draw.
	static uint32_t _tile_base_variant(uint32_t p_features) {
		const uint32_t bits = p_features & (TILE_SHADER_NATIVE_FOG | TILE_SHADER_WORLD_REFLECTIONS | TILE_SHADER_EXTENDED_SHADING);
		return TILE_SHADER_BASE_FIRST + (bits >> 1) + ((p_features & TILE_SHADER_COMPACT_NORMAL) ? 8u : 0u);
	}

	static uint32_t _tile_local_variant(uint32_t p_features, bool p_has_compact_attachment) {
		const uint32_t first = p_has_compact_attachment ? TILE_SHADER_LOCAL_MRT_FIRST : TILE_SHADER_LOCAL_FIRST;
		return first + (p_features & TILE_SHADER_AREA_LIGHTS) + ((p_features & TILE_SHADER_EXTENDED_SHADING) ? 2u : 0u);
	}

	static uint32_t _tile_sharp_variant(uint32_t p_features, bool p_has_compact_attachment) {
		const uint32_t first = p_has_compact_attachment ? TILE_SHADER_SHARP_MRT_FIRST : TILE_SHADER_SHARP_FIRST;
		return first + ((p_features & TILE_SHADER_NATIVE_FOG) ? 1u : 0u) + ((p_features & TILE_SHADER_EXTENDED_SHADING) ? 2u : 0u);
	}

	struct TilePipelineKey {
		RD::FramebufferFormatID fb_format = 0;
		uint32_t subpass = 1;
		uint32_t variant = 0;
		uint32_t view_features = 0;
		uint32_t spec_packed_0 = 0;
		uint32_t spec_packed_1 = 0;
		float spec_packed_2 = 1.0f;
		bool has_compact_attachment = false;
		bool preserve_alpha = false;

		bool operator==(const TilePipelineKey &p_other) const {
			return fb_format == p_other.fb_format && subpass == p_other.subpass && variant == p_other.variant &&
					view_features == p_other.view_features && spec_packed_0 == p_other.spec_packed_0 &&
					spec_packed_1 == p_other.spec_packed_1 && spec_packed_2 == p_other.spec_packed_2 &&
					has_compact_attachment == p_other.has_compact_attachment && preserve_alpha == p_other.preserve_alpha;
		}

		static uint32_t hash(const TilePipelineKey &p_key) {
			uint32_t h = hash_murmur3_one_64(p_key.fb_format);
			h = hash_murmur3_one_32(p_key.subpass, h);
			h = hash_murmur3_one_32(p_key.variant, h);
			h = hash_murmur3_one_32(p_key.view_features, h);
			h = hash_murmur3_one_32(p_key.spec_packed_0, h);
			h = hash_murmur3_one_32(p_key.spec_packed_1, h);
			h = hash_murmur3_one_float(p_key.spec_packed_2, h);
			h = hash_murmur3_one_32(p_key.has_compact_attachment, h);
			h = hash_murmur3_one_32(p_key.preserve_alpha, h);
			return hash_fmix32(h);
		}
	};
	// Render-thread interning preserves full key equality even if the 32-bit hashes collide.
	struct TilePipelineJob {
		TilePipelineKey key;
		RID shader;
		uint32_t id = 0;
		uint32_t hash() const { return id; }
	};
	HashMap<TilePipelineKey, TilePipelineJob, TilePipelineKey> tile_lighting_pipelines;
	PipelineHashMapRD<TilePipelineJob, RenderAngeUnified, void (RenderAngeUnified::*)(TilePipelineJob)> tile_pipeline_tasks;

	KullaContyLut kulla_conty_lut;
	RID water_absorption_lut;
	WaterTexturesLut water_textures;
	friend class WaterRTReflections;
	WaterRTReflections water_rt;
	RID current_water_caustics, current_water_height, current_water_shafts, current_water_wave;
	ZBinLightGrid zbin_light_grid;
	RID rsm_cloud_environment;
	uint64_t rsm_cloud_generation = 0;
	RealtimeHybridGI hybrid_gi;
	NearVolumetricFog near_fog;
	ScreenVolumetricCloud screen_cloud;
	HalfResLocalFog local_fog;
	WorldVolumetricShafts world_shafts;
	AngeGpuDriverQuirks driver_quirks;
	WorldVoxelGI world_voxels;
	uint64_t world_voxels_touched_frame = UINT64_MAX;
	struct VoxelSurface {
		uint64_t instance_revision;
		uint64_t material_version;
		uint32_t shader_generation;
	};
	LocalVector<VoxelSurface> voxel_surfaces;
	uint64_t voxel_revision = 0;
	bool voxel_surfaces_valid = false;
	bool _update_voxel_surfaces(const PagedArray<RenderGeometryInstance *> &p_region);
	float world_probe_gain = 0.0f;

	RendererRD::AerialPerspective aerial_perspective;
	RendererRD::MobileFog mobile_fog;

	struct DirectionalShadowTiles {
		DirectionalShadowMinmaxShaderRD shader;
		RID version;
		RID pipelines[2];
		RID raw;
		RID dilated;
		RID fallback;
		RID source_atlas;
		Size2i size;
		Size2i quadrant_tiles;
		bool active = false;

		RID texture_for(RID p_atlas) const {
			return active && source_atlas.is_valid() && source_atlas == p_atlas ? dilated : fallback;
		}
	} shadow_tiles;
	void _update_directional_shadow_tiles(const RenderDataRD *p_render_data, bool p_directional_reused);

	SdsmReduceShaderRD sdsm_shader;
	RID sdsm_version;
	RID sdsm_pipeline;
	RID unified_params_ubo;
	ScreenGITextures current_screen_gi;
	RID current_prev_depth_tex;
	RID transparent_hiz;
	WaterFFT water_fft;
	WaterFFT::Textures water_maps;
	AngeUnifiedParamsUBO active_ubo_cpu = {};
	WaterProjectedArea water_area;

	static constexpr uint32_t MAX_TILE_RECEIVER_MASKS = 4;
	struct TileLightingPushConstant {
		uint32_t probe_count = 0;
		uint32_t receiver_masks[MAX_TILE_RECEIVER_MASKS] = {};
	} tile_lighting_constants;
	static_assert(sizeof(TileLightingPushConstant) == 20);
	uint32_t receiver_mask_count = 0;
	bool gbuffer_has_fractional_alpha = false;
	uint8_t gbuffer_model_mask = SceneShaderAngeUnified::ShaderData::GBUF_MODEL_FOLIAGE |
			SceneShaderAngeUnified::ShaderData::GBUF_MODEL_CLEARCOAT |
			SceneShaderAngeUnified::ShaderData::GBUF_MODEL_CHARACTER;

	bool disable_ubershaders = false;
	bool use_dual_src_tile_fog = false;

	// View-owned observations only. Never retain materials, geometry, or a
	// pipeline RID across calls: shader edits clear the owning pipeline cache.
	struct SpatialPassLayout {
		RD::FramebufferFormatID format = RD::INVALID_FORMAT_ID;
		uint32_t subpass = 0;
		bool reactive = false;
	};
	struct SpatialView {
		RID scenario;
		SpatialPassLayout gbuffer;
		SpatialPassLayout forward;
		SpatialPassLayout alpha;
		SceneShaderAngeUnified::ShaderSpecialization specialization = {};
		uint32_t features = 0;
		bool reverse_cull = false;
		bool defer_fog = false;
	};

	void _set_spatial_fog_specialization(SceneShaderAngeUnified::ShaderSpecialization &r_spec, RID p_environment) const;
	Error _spatial_prewarm_request(const Dictionary &p_request, bool &r_shader_ready, bool &r_pipeline_ready, bool &r_observed_layout);

	class RenderBufferDataAngeUnified : public RenderBufferCustomDataRD {
		GDCLASS(RenderBufferDataAngeUnified, RenderBufferCustomDataRD);

	public:
		SpatialView spatial_view;
		RenderSceneBuffersRD *render_buffers = nullptr;
		Size2i allocated_size;
		RD::DataFormat allocated_color_format = RD::DATA_FORMAT_MAX;
		uint32_t allocated_views = 0;

		RID gbuf0; // RGBA8_UNORM: Albedo.rgb + Roughness
		RID gbuf1; // RGB10A2_UNORM: OctNormal(10+10) + ParamB(10) + ShadingModel(2)
		RID gbuf2; // RGBA8_UNORM: AO + ParamG + ParamB2 + Flags
		RID gbuf_depth[2]; // R32F history when hardware depth cannot be an input attachment.

		RID last_resolved_color;
		RID last_resolved_depth;
		ScreenGIHistory screen_history;
		WaterReflectionBuffers water_reflections;
		WaterCausticsCache water_caustics;
		WaterBudgetView water_budget;
		WaterBudgetGovernor draw_budget;
		NearVolumetricFog::History fog_history;
		ScreenVolumetricCloud::History cloud_history;
		HalfResAirHistory local_history, shaft_history;

		struct ShadowDistribution {
			RID buffer;
			RID scenario;
			uint32_t layers = 0;
			uint64_t last_view_frame = 0;
			uint64_t next_sample_frame = 0;
			uint64_t generation = 0;
			uint64_t pending_generation = 0;
			Size2i size;
			Transform3D camera;
			Projection projection;
			Vector2 depths;
			bool pending = false;
			bool requested = false;
		} sdsm;

		uint32_t depth_ping_index = 0;
		uint32_t curr_depth_ping = 0;
		uint32_t last_valid_depth_ping = 0;
		bool prev_frame_valid = false;
		bool velocity_static_cleared = false;
		RID cleared_reactive_mask;

		struct MainFBCacheEntry {
			RID fb;
			RID color_tex;
			RID depth_tex;
			RID gbuf0_rid;
			RID vis_tex;
			RID vel_tex;
			RID lit_color_rid;
			RID output;
			uint32_t views = 0;
			uint32_t forward_subpass = 2;
			uint32_t tile_subpass = 1;
		};
		MainFBCacheEntry cached_main_fb[512];

		struct GBufferInputUsetEntry {
			RID shader_rd;
			RID gbuf0_rid;
			RID gbuf_depth_rid;
			RID uset;
		};
		GBufferInputUsetEntry cached_gbuf_input_uset[2][6];

		void clear_cached_handles() {
			spatial_view = {};
			for (int i = 0; i < 512; i++) {
				cached_main_fb[i] = MainFBCacheEntry();
			}
			for (int i = 0; i < 2; i++) {
				for (int j = 0; j < 6; j++) {
					cached_gbuf_input_uset[i][j] = GBufferInputUsetEntry();
				}
			}
		}

		void ensure_allocated(RD::DataFormat p_color_format);
		void sync_depth_ping(uint32_t p_ping);
		RID get_depth_ping(uint32_t p_ping) const;
		RID tile_color;
		RID lit_color;
		RID compact_normal;
		bool gbuf0_wide = false;
		void set_normal_export(bool p_needed, bool p_wide_roughness = true);
		RID get_main_multipass_fb(RID p_output, bool p_use_flora = false, bool p_flora_desktop_compute = false, bool p_flora_has_velocity = false, bool p_water_input = false, uint32_t p_fog_subpass_mode = 0u, uint32_t *r_forward_subpass = nullptr, uint32_t *r_tile_subpass = nullptr);
		RID get_single_forward_fb(bool p_resolve_depth = false);
		RID get_gbuffer_input_uniform_set(RID p_tile_shader_rd, uint32_t p_pass_slot = 0u);
		RID get_fog_compose_input_uniform_set(RID p_tile_shader_rd, RID p_scene_color_in);
		RID get_motion_vectors_fb(bool p_depth = true);
		RID ensure_half_res_alpha_fb(RID &r_color_texture, RID &r_depth_texture, RID &r_depth_fb, Size2i &r_half_size);
		void tick_half_res_alpha_idle();

		bool half_res_alpha_used_this_frame = false;
		uint32_t half_res_alpha_idle_frames = 0;

		virtual void free_data() override;
		virtual void configure(RenderSceneBuffersRD *p_render_buffers) override;
	};

	static void _receive_shadow_depths(const PackedByteArray &p_bytes, const Ref<RenderBufferDataAngeUnified> &p_data, uint64_t p_generation);
	void _sample_shadow_depths(const Ref<RenderBufferDataAngeUnified> &p_data, const Projection &p_projection, uint64_t p_frame);
	virtual Vector2 get_shadow_receiver_depths(const Ref<RenderSceneBuffers> &p_buffers, RID p_scenario, uint32_t p_layers, const CameraData &p_camera) override;

	virtual void setup_render_buffer_data(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	struct LTC {
		RID lut1_texture;
		RID lut2_texture;
	} ltc;

	enum PassMode {
		PASS_MODE_GBUFFER,
		PASS_MODE_COLOR,
		PASS_MODE_COLOR_TRANSPARENT,
		PASS_MODE_SEPARATE_TRANSLUCENCY,
		PASS_MODE_REACTIVE_OPAQUE,
		PASS_MODE_SHADOW,
		PASS_MODE_SHADOW_DP,
		PASS_MODE_DEPTH_MATERIAL,
		PASS_MODE_COMPACT,
		PASS_MODE_RSM,
		PASS_MODE_VOXEL,
		PASS_MODE_MOTION_VECTORS,
	};

	struct NativePassSelection {
		PassMode pass_mode = PASS_MODE_COLOR;
		SceneShaderAngeUnified::ShaderVersion version = SceneShaderAngeUnified::SHADER_VERSION_MAX;
		SceneShaderAngeUnified::ShaderVersion lightmap_version = SceneShaderAngeUnified::SHADER_VERSION_MAX;
		RD::FramebufferFormatID framebuffer_format = 0;
		uint32_t subpass = 0;

		SceneShaderAngeUnified::ShaderVersion version_for_surface(bool p_uses_lightmap) const {
			return p_uses_lightmap ? lightmap_version : version;
		}
	};

	static bool _select_native_pass(PassMode p_pass_mode, uint32_t p_view_count, bool p_defer_opaque_fog, RD::FramebufferFormatID p_framebuffer_format, uint32_t p_subpass, NativePassSelection &r_selection, bool p_write_reactive = false);

	struct RenderElementInfo;

	struct WaterDraw {
		uint32_t index;
		Rect2 projected;
		bool has_local_lights;
		bool skip_grid;
	};

	struct RenderListParameters {
		GeometryInstanceSurfaceDataCache **elements = nullptr;
		RenderElementInfo *element_info = nullptr;
		int element_count = 0;
		bool reverse_cull = false;
		PassMode pass_mode = PASS_MODE_GBUFFER;
		uint32_t view_count = 1;
		RID render_pass_uniform_set;
		bool force_wireframe = false;
		Vector2 uv_offset;
		SceneShaderAngeUnified::ShaderSpecialization base_specialization;
		uint32_t forward_features = 0;
		float lod_distance_multiplier = 0.0f;
		float screen_mesh_lod_threshold = 0.0f;
		RD::FramebufferFormatID framebuffer_format = 0;
		uint32_t element_offset = 0;
		uint32_t subpass = 0;
		bool use_material_feedback = false;
		bool dynamic_motion_only = false;
		bool alpha_motion_only = false;
		bool allow_reflection_probes = true;
		uint32_t water_quality = 0;
		bool water_input = false;
		bool water_early_z = false;
		bool water_subpass_early_z = false;
		SceneShaderAngeUnified::ShaderVersion water_prepass_version = SceneShaderAngeUnified::SHADER_VERSION_MAX;
		bool water_underside = false;
		bool water_depth_write = false;
		const TileLightFeatures *water_zbin = nullptr;
		const WaterDraw *water_draws = nullptr;
		bool lake_ppr = false;
		RD::FramebufferFormatID fused_format = 0;
		int fused_subpass = -1;
		bool defer_opaque_fog = false;
		bool write_reactive = false;
		bool half_res_alpha = false;
		bool incomplete_shadow = false;
		NativePassSelection native_pass;
		const RenderDataRD *external_prepared_render_data = nullptr;

		RenderListParameters(GeometryInstanceSurfaceDataCache **p_elements, RenderElementInfo *p_element_info, int p_element_count, bool p_reverse_cull, PassMode p_pass_mode, RID p_render_pass_uniform_set, SceneShaderAngeUnified::ShaderSpecialization p_base_specialization, bool p_force_wireframe = false, const Vector2 &p_uv_offset = Vector2(), float p_lod_distance_multiplier = 0.0f, float p_screen_mesh_lod_threshold = 0.0f, uint32_t p_view_count = 1, uint32_t p_element_offset = 0, bool p_use_material_feedback = false) {
			elements = p_elements;
			element_info = p_element_info;
			element_count = p_element_count;
			reverse_cull = p_reverse_cull;
			pass_mode = p_pass_mode;
			view_count = p_view_count;
			render_pass_uniform_set = p_render_pass_uniform_set;
			force_wireframe = p_force_wireframe;
			uv_offset = p_uv_offset;
			lod_distance_multiplier = p_lod_distance_multiplier;
			screen_mesh_lod_threshold = p_screen_mesh_lod_threshold;
			element_offset = p_element_offset;
			base_specialization = p_base_specialization;
			use_material_feedback = p_use_material_feedback;
		}
	};

	struct NativeSurfacePipelineOverride {
		SceneShaderAngeUnified::ShaderData *shader = nullptr;
		RID material_uniform_set;
	};

	struct NativeSurfacePipelineSelection {
		SceneShaderAngeUnified::ShaderData *shader = nullptr;
		SceneShaderAngeUnified::MaterialData *used_material = nullptr;
		void *mesh_surface = nullptr;
		RID material_uniform_set;
		SceneShaderAngeUnified::ShaderData::CullVariant cull_variant = SceneShaderAngeUnified::ShaderData::CULL_VARIANT_MAX;
		SceneShaderAngeUnified::ShaderData::PipelineKey base_key = {};

		RD::PolygonCullMode get_cull_mode() const {
			return shader->get_cull_mode_from_cull_variant(cull_variant);
		}
	};

	struct PreparedExternalPreDrawItem {
		int element_index = 0;
		NativeSurfacePipelineSelection selected;
		RendererRD::ExternalPacketPipelineRequest request;
		bool shader_ready = false;
	};
	LocalVector<PreparedExternalPreDrawItem> prepared_external_pre_draw_items;

	static bool _select_native_surface_pipeline(const RenderListParameters &p_params, uint32_t p_element,
			const NativeSurfacePipelineOverride &p_override, NativeSurfacePipelineSelection &r_selection);
	static RendererRD::ExternalPacketPipelineRequest _external_pipeline_request(const RenderListParameters &, const GeometryInstanceSurfaceDataCache &, const NativeSurfacePipelineSelection &);
	void _prepare_external_color(const RenderListParameters &);

	void _render_shadow_pass(RID p_light, RID p_shadow_atlas, int p_pass, const PagedArray<RenderGeometryInstance *> &p_instances, float p_lod_distance_multiplier = 0.0f, float p_screen_mesh_lod_threshold = 0.0f, bool p_open_pass = true, bool p_close_pass = true, bool p_clear_region = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Transform3D &p_main_cam_transform = Transform3D(), const RenderDataRD *p_scene_render_data = nullptr);
	void _render_shadow_begin();
	void _render_shadow_append(RID p_framebuffer, const PagedArray<RenderGeometryInstance *> &p_instances, const Projection &p_projection, const Transform3D &p_transform, float p_zfar, float p_bias, float p_normal_bias, bool p_use_dp, bool p_use_dp_flip, bool p_use_pancake, float p_lod_distance_multiplier = 0.0f, float p_screen_mesh_lod_threshold = 0.0f, const Rect2i &p_rect = Rect2i(), bool p_flip_y = false, bool p_clear_region = true, bool p_begin = true, bool p_end = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Transform3D &p_main_cam_transform = Transform3D(), bool p_is_directional = false, int32_t p_cascade_index = 0, PassMode p_override_mode = PASS_MODE_SHADOW, float p_split_far = 0.0f);
	void _render_shadow_process();
	bool _render_shadow_end(Ref<RenderSceneBuffersRD> p_rb = Ref<RenderSceneBuffersRD>(), bool p_far_leaf_cutout = true, uint32_t p_directional_count = 0, bool p_partial_directional = false, bool p_stamp_timestamps = true, bool p_stamp_dir_timestamp = true, const RenderDataRD *p_scene_render_data = nullptr);

	// The directional texture is shared by all views. Only retain one complete
	// single-light layout. Other writers invalidate it before drawing.
	struct DirectionalCascadeCache {
		struct Caster {
			const RenderGeometryInstance *instance = nullptr;
			uint64_t revision = 0;
			float lod_bias = 0;
		};
		struct Cascade {
			bool valid = false;
			Rect2i rect;
			Projection projection;
			Transform3D transform;
			LocalVector<Caster> casters;
		} cascades[4];

		RID atlas;
		RID light;
		RID scenario;
		RID environment;
		ObjectID buffers;
		RID camera;
		Transform3D camera_transform;
		Projection camera_projection;
		uint32_t layers = 0;
		uint32_t count = 0;
		uint64_t epoch = 0;
		uint64_t light_version = 0;
		float lod_threshold = 0;
		bool far_leaf_cutout = false;

		void invalidate() {
			for (Cascade &cascade : cascades) {
				cascade.valid = false;
			}
		}
	} directional_cache;

	struct ShadowMinmax {
		ShadowMinmaxShaderRD shader;
		RID version;
		RID pipeline;
		RID atlas;
		int size = 0;
		RID texture;
		RID uniform_set;
		RID tiles_8;
		bool valid = false;
	} shadow_minmax;

	void _update_shadow_minmax(bool p_needed, bool p_draw_directional);
	uint32_t _prepare_directional_shadow_cache(const RenderDataRD *p_render_data, bool p_far_leaf_cutout);
	void _render_scene_shadows(RenderDataRD *p_render_data, RID p_primary_sun, const Vector3 &p_sun_direction, bool p_tile_pcss = false);
	TileLightFeatures _build_unified_lighting_and_shadows(RenderDataRD *p_render_data, Ref<RenderBufferDataAngeUnified> p_rb_data, bool p_is_reflection_probe, const Color &p_default_bg_color, const Color &p_flat_reflection, bool p_water, bool p_has_water, bool p_time_water);
	void _ensure_3d_resources();
	void _ensure_tile_lighting_shader();
	RID _get_tile_lighting_shader(uint32_t p_variant);
	void _request_tile_lighting_pipeline(const TilePipelineKey &p_key, bool p_priority);
	void _compile_tile_pipeline(TilePipelineJob p_job);
	RID _get_tile_base_uniform_set(uint32_t p_variant, RID p_tile_shader_rd);

	Error _plan_native_material_recipe(RID p_material, RID p_mesh, uint32_t p_surface, RD::FramebufferFormatID p_actual_format, RendererRD::NativeMaterialRecipeRoster &r_plan, uint32_t p_limit = 256, uint32_t p_allowed_rejections = 0);
	static Error build_native_material_fixed_pass_data(Vector<uint8_t> &r_instance, Vector<uint8_t> &r_implementation, Vector<uint8_t> &r_cluster, Vector<uint8_t> &r_push);

	void _populate_base_uniforms(LocalVector<RD::Uniform> &r_uniforms, bool p_native_sources = false);
	void _populate_render_pass_uniforms(LocalVector<RD::Uniform> &r_uniforms, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture = false, bool p_native_sources = false);

	struct RenderPassUsetKey {
		RID shader_rd;
		RID ap_tex[2];
		RID cloud_plate, near_volume, near_shafts;
		WaterFFT::Textures water;
		RID scene_ubo;
		RID inst_buf;
		RID rad;
		RID next_rad;
		RID ref_tex;
		RID sh_tex;
		RID dsh_tex;
		RID dsh_minmax;
		RID dsh_tiles;
		RID lightmaps[MAX_LIGHTMAPS * 2];
		RID dtex;
		RID normal_roughness;
		RID ctex;
		RID decal_sampler;
		RID proj_sampler;
		RID sampler_rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_MAX][RSE::CANVAS_ITEM_TEXTURE_REPEAT_MAX];
		RID fb_buf;
		RID unified_ubo;
		RID gi_l0;
		RID gi_l1;
		RID short_range;
		RID zbin_buf;
		RID prev_depth;
		RID bent_normal;
		RID lin_depth;
		RID voxel_probes;
		RID voxel_geom;
		RID voxel_params;
		RID screen_rad;
		RID pre_exposure;
		RID water_depth, water_hiz, water_radiance, water_input, lake_reflection, water_dispatch;
		RID water_reflection_resolved, water_caustics_map, water_height_grid, water_shafts, water_scene_color_full, water_wave_field, water_reflection_guide;
	};
	static constexpr uint32_t RP_USET_MEMO_HASH_BUCKETS = 32;
	static constexpr uint32_t RP_USET_MEMO_WATER_BUCKET = RP_USET_MEMO_HASH_BUCKETS + 0u;
	static constexpr uint32_t RP_USET_MEMO_WATER_PREPASS_BUCKET = RP_USET_MEMO_HASH_BUCKETS + 1u;
	static constexpr uint32_t RP_USET_MEMO_WATER_HALF_RES_BUCKET = RP_USET_MEMO_HASH_BUCKETS + 2u;
	static constexpr uint32_t RP_USET_MEMO_BUCKETS = RP_USET_MEMO_HASH_BUCKETS + 3u;
	struct RenderPassUsetMemoEntry {
		RenderPassUsetKey key;
		RID uset;
	};
	RenderPassUsetMemoEntry rp_uset_memo[RP_USET_MEMO_BUCKETS][2];
	uint8_t rp_uset_memo_next[RP_USET_MEMO_BUCKETS] = {};
	LocalVector<RD::Uniform> rp_uniform_template;
	bool rp_uniform_template_initialized = false;

	ObjectID cached_flora_shadow_obj;
	StringName cached_flora_shadow_method;
	int cached_flora_shadow_argc = -1;
	RID dir_overlay_dirty_atlas;
	Rect2i dir_overlay_dirty_rect[RendererRD::LightStorage::MAX_DIRECTIONAL_STATIC_CASCADES];

	void _build_base_render_pass_uset_key(RenderPassUsetKey &r_key, RID p_shader_rd, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture = false);
	RID _resolve_cached_render_pass_uset(const RenderPassUsetKey &p_key, uint32_t p_bucket, const RendererRD::MaterialStorage::Samplers &p_samplers);
	RID _get_cached_render_pass_uniform_set(RID p_shader_rd, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture = false, RID p_scene_ubo_override = RID());

	RID _setup_render_pass_uniform_set(RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas = false, uint32_t p_pass_offset = 0u, Error *p_error = nullptr, Vector<RD::Uniform> *p_native_sources = nullptr);
	RID _setup_tile_lighting_pass_uniform_set(const RenderDataRD *p_render_data, bool p_is_multiview, RID p_tile_shader_rd, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers);

	uint64_t lightmap_texture_array_version = 0xFFFFFFFF;
	void _update_render_base_uniform_set(Error *p_error = nullptr, Vector<RD::Uniform> *p_native_sources = nullptr);

	void _fill_instance_data(RenderListType p_render_list, uint32_t p_offset = 0, int32_t p_max_elements = -1, bool p_update_buffer = true, bool p_gbuffer_only = false);
	static bool _is_moving_instance(const GeometryInstanceSurfaceDataCache *p_surface);
	Rect2i _separate_translucency_rect(const RenderSceneDataRD &p_scene, Size2i p_size) const;
	void _fill_render_list(RenderListType p_render_list, const RenderDataRD *p_render_data, PassMode p_pass_mode, bool p_append = false, bool p_defer_fog = false, LocalVector<GeometryInstanceSurfaceDataCache *> *p_generated_surfaces = nullptr);

	void _setup_environment(const RenderDataRD *p_render_data, bool p_no_fog, const Size2i &p_screen_size, const Size2 &p_viewport_size, const Color &p_default_bg_color, bool p_opaque_render_buffers = false, bool p_pancake_shadows = false, RID p_radiance = RID(), bool p_capture_ubo_cache = false);
	RID _setup_half_res_scene_ubo(const RenderDataRD *p_render_data, const Size2i &p_half_size);
	void _setup_lightmaps(const RenderDataRD *p_render_data, const PagedArray<RID> &p_lightmaps, const Transform3D &p_cam_transform);

	RID render_base_uniform_set;
	RID tile_base_uniform_sets[TILE_SHADER_VARIANT_MAX];
	RID native_qualification_zero_storage_buffer;
	RID native_qualification_zero_uniform_buffer;

	RD::FramebufferFormatID last_external_opaque_fb_format = RD::INVALID_FORMAT_ID;
	RD::FramebufferFormatID last_external_transparent_fb_format = RD::INVALID_FORMAT_ID;
	RD::FramebufferFormatID last_external_reactive_fb_format = RD::INVALID_FORMAT_ID;
	RD::FramebufferFormatID last_external_shadow_fb_format = RD::INVALID_FORMAT_ID;
	uint32_t last_external_opaque_subpass = 0;
	uint32_t last_external_transparent_subpass = 0;
	bool last_external_opaque_defer_fog = false;
	RD::FramebufferFormatID last_external_separate_transparent_fb_format = RD::INVALID_FORMAT_ID;
	RD::FramebufferFormatID last_external_non_tile_opaque_fb_format = RD::INVALID_FORMAT_ID;
	uint32_t last_external_non_tile_opaque_subpass = 0;
	bool external_depth_copy_pso_warmed = false;
	static bool _is_auxiliary_warmup_viewport_size(const Size2i &p_internal_size);
	static RID _resolve_scene_viewport(const RenderDataRD *p_render_data);

	struct ExternalPipelineWarmKey {
		RID shader_rid;
		RD::VertexFormatID vertex_format_id = 0;
		RD::FramebufferFormatID fb_format = RD::INVALID_FORMAT_ID;
		uint32_t subpass = 0;
		RD::PolygonCullMode cull_mode = RD::POLYGON_CULL_MAX;
		RSE::PrimitiveType primitive = RSE::PRIMITIVE_MAX;
		RendererRD::ExternalPacketPass pass = RendererRD::ExternalPacketPass::OPAQUE;
		bool half_res_add_zero_alpha = false;
		bool instance64 = false;

		bool operator==(const ExternalPipelineWarmKey &p_other) const {
			return shader_rid == p_other.shader_rid &&
					vertex_format_id == p_other.vertex_format_id &&
					fb_format == p_other.fb_format &&
					subpass == p_other.subpass &&
					cull_mode == p_other.cull_mode &&
					primitive == p_other.primitive &&
					pass == p_other.pass &&
					half_res_add_zero_alpha == p_other.half_res_add_zero_alpha &&
					instance64 == p_other.instance64;
		}
	};

	struct ExternalPipelineWarmKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const ExternalPipelineWarmKey &p_key) {
			uint32_t h = hash_murmur3_one_64(p_key.shader_rid.get_id());
			h = hash_murmur3_one_64(uint64_t(p_key.vertex_format_id), h);
			h = hash_murmur3_one_64(uint64_t(p_key.fb_format), h);
			h = hash_murmur3_one_32(p_key.subpass, h);
			h = hash_murmur3_one_32(uint32_t(p_key.cull_mode), h);
			h = hash_murmur3_one_32(uint32_t(p_key.primitive), h);
			h = hash_murmur3_one_32(uint32_t(p_key.pass), h);
			h = hash_murmur3_one_32((p_key.half_res_add_zero_alpha ? 1u : 0u) | (p_key.instance64 ? 2u : 0u), h);
			return hash_fmix32(h);
		}
	};

	static constexpr uint32_t MAX_EXTERNAL_PIPELINE_WARM_CACHE = 2048;
	HashSet<ExternalPipelineWarmKey, ExternalPipelineWarmKeyHasher> warmed_external_pipelines;

	struct LightmapData {
		float normal_xform_and_specular_intensity[12];
		float texture_size[2];
		float exposure_normalization;
		uint32_t flags;
	};

	struct LightmapCaptureData {
		float sh[9 * 4];
	};

	struct SceneState {
		MultiUmaBuffer<1u, 64u> uniform_buffers = MultiUmaBuffer<1u, 64u>("AngeUnified::uniform_buffers");
		MultiUmaBuffer<1u, 16u> half_res_uniform_buffers = MultiUmaBuffer<1u, 16u>("AngeUnified::half_res_uniform_buffers");
		LocalVector<uint8_t> last_main_ubo_bytes;
		RID last_main_ubo_rid;

		struct PushConstantUbershader {
			SceneShaderAngeUnified::ShaderSpecialization specialization;
			SceneShaderAngeUnified::UbershaderConstants constants;
		};

		struct PushConstant {
			uint32_t uv_offset_or_receiver_slot;
			uint32_t base_index;
			uint32_t multimesh_motion_vectors_current_offset;
			uint32_t multimesh_motion_vectors_previous_offset;
			PushConstantUbershader ubershader;
		};

		static_assert(sizeof(PushConstant) == 32 && offsetof(PushConstant, ubershader) == 16);

		struct InstanceData {
			float transform[12];
			float compressed_aabb_position[4];
			float compressed_aabb_size[3];
			uint32_t material_feedback_index;
			float uv_scale[4];
			uint32_t flags;
			uint32_t instance_uniforms_ofs;
			uint32_t gi_offset;
			uint32_t layer_mask;
			float prev_transform[12];
			float lightmap_uv_scale[4];
			uint32_t reflection_probes[2];
			uint32_t omni_lights[2];
			uint32_t spot_lights[2];
			uint32_t area_lights[2];
			uint32_t decals[2];
			float material_reactive;
			uint32_t padding;
#ifdef REAL_T_IS_DOUBLE
			float model_precision[4];
			float prev_model_precision[4];
#endif

			inline void set_lightmap_uv_scale(const Rect2 &p_rect) {
#ifdef REAL_T_IS_DOUBLE
				lightmap_uv_scale[0] = p_rect.position.x;
				lightmap_uv_scale[1] = p_rect.position.y;
				lightmap_uv_scale[2] = p_rect.size.x;
				lightmap_uv_scale[3] = p_rect.size.y;
#else
				*reinterpret_cast<Rect2 *>(lightmap_uv_scale) = p_rect;
#endif
			}

			inline void set_compressed_aabb(const AABB &p_aabb) {
#ifdef REAL_T_IS_DOUBLE
				compressed_aabb_position[0] = p_aabb.position.x;
				compressed_aabb_position[1] = p_aabb.position.y;
				compressed_aabb_position[2] = p_aabb.position.z;
				compressed_aabb_size[0] = p_aabb.size.x;
				compressed_aabb_size[1] = p_aabb.size.y;
				compressed_aabb_size[2] = p_aabb.size.z;
#else
				*reinterpret_cast<Vector3 *>(compressed_aabb_position) = p_aabb.position;
				*reinterpret_cast<Vector3 *>(compressed_aabb_size) = p_aabb.size;
#endif
			}

			inline void set_uv_scale(const Vector4 &p_uv_scale) {
#ifdef REAL_T_IS_DOUBLE
				uv_scale[0] = p_uv_scale.x;
				uv_scale[1] = p_uv_scale.y;
				uv_scale[2] = p_uv_scale.z;
				uv_scale[3] = p_uv_scale.w;
#else
				*reinterpret_cast<Vector4 *>(uv_scale) = p_uv_scale;
#endif
			}
		};

		static_assert(offsetof(InstanceData, material_reactive) == 216);
		static_assert(std::is_trivially_destructible_v<InstanceData>);
		static_assert(std::is_trivially_constructible_v<InstanceData>);

		MultiUmaBuffer<1u, 4u> instance_buffer[RENDER_LIST_MAX] = {
			MultiUmaBuffer<1u, 4u>("ANGE_RENDER_LIST_OPAQUE"),
			MultiUmaBuffer<1u, 4u>("ANGE_RENDER_LIST_CUSTOM_FORWARD"),
			MultiUmaBuffer<1u, 4u>("ANGE_RENDER_LIST_ALPHA"),
			MultiUmaBuffer<1u, 4u>("ANGE_RENDER_LIST_ALPHA_AFTER_DOF"),
			MultiUmaBuffer<1u, 4u>("ANGE_RENDER_LIST_SECONDARY")
		};
		InstanceData *curr_gpu_ptr[RENDER_LIST_MAX] = {};

		LightmapData lightmaps[MAX_LIGHTMAPS];
		RID lightmap_ids[MAX_LIGHTMAPS];
		bool lightmap_has_sh[MAX_LIGHTMAPS];
		uint32_t lightmaps_used = 0;
		uint32_t max_lightmaps = MAX_LIGHTMAPS;
		RID lightmap_buffer;

		LightmapCaptureData *lightmap_captures = nullptr;
		uint32_t max_lightmap_captures = 2048;
		RID lightmap_capture_buffer;

		bool used_screen_texture = false;
		bool used_depth_texture = false;
		bool need_normal_roughness = false;
		bool used_linear_hiz = false;
		bool used_lake = false;
		AABB lake_bounds;
		AABB lake_cull_aabb;
		bool lake_cull_safe = true;
		bool used_lightmap = false;
		bool used_opaque_stencil = false;
		bool has_alpha_stencil = false;
		bool has_sep_trans_stencil = false;
		bool has_dynamic_opaque_motion = false;
		bool has_moving_alpha_motion = false;
		bool has_static_alpha_motion = false;
		bool has_reactive_opaque = false;
		bool has_depth_writing_custom_forward = false;
		bool has_depth_writing_alpha = false;
		bool has_custom_gbuffer_depth = false;

		struct ShadowPass {
			uint32_t element_from = 0;
			uint32_t element_count = 0;
			bool flip_cull = false;
			bool flip_y = false;
			PassMode pass_mode = PASS_MODE_SHADOW;

			RID rp_uniform_set;
			float lod_distance_multiplier = 0.0f;
			float screen_mesh_lod_threshold = 0.0f;

			RID framebuffer;
			Rect2i rect;
			Rect2i scissor_rect;
			Rect2i dp_render_area;
			bool clear_depth = true;
			bool is_directional = false;
			RID light;
			uint64_t light_version = 0;
			bool pancake = false;
			int32_t cascade_index = 0;
			Projection projection;
			Transform3D transform;
			float zfar = 0.0f;
			float split_far = 0.0f;
		};

		LocalVector<ShadowPass> shadow_passes;

		void grow_instance_buffer(RenderListType p_render_list, uint32_t p_req_element_count, bool p_append);
		void shrink_idle_uma_buffers() {
			for (int i = 0; i < RENDER_LIST_MAX; ++i) {
				if (instance_buffer[i].shrink_if_idle()) {
					curr_gpu_ptr[i] = nullptr;
				}
			}
			uniform_buffers.shrink_if_idle();
		}
	} scene_state;

	// The directional atlas is shared across views. Only its last complete
	// contents can be reused, and only for the identical ordered draw list.
	struct DirectionalShadowCache {
		struct Flora {
			uint64_t shadow_key = 0;
			uint64_t rb_id = 0;
			ObjectID callback_id;
			StringName method;
			bool has_shadow = false;
			bool accepts_cutout = false;

			bool operator==(const Flora &p_other) const {
				return has_shadow == p_other.has_shadow && shadow_key == p_other.shadow_key && rb_id == p_other.rb_id &&
						callback_id == p_other.callback_id && method == p_other.method && accepts_cutout == p_other.accepts_cutout;
			}
		} flora;
		struct Caster {
			RID vertices;
			RID shadow_vertices;
			const void *surface;
			RID shader_version;
			RID material;
			RID material_uniform_set;
			uint64_t code_revision;
			uint64_t param_revision;
			Transform3D transform;
			uint32_t lod;
			bool double_sided;
			bool mirror;
			bool non_uniform_scale;
			bool shared;

			bool operator==(const Caster &p_other) const {
				return vertices == p_other.vertices && shadow_vertices == p_other.shadow_vertices && surface == p_other.surface &&
						shader_version == p_other.shader_version && code_revision == p_other.code_revision && shared == p_other.shared &&
						material == p_other.material && material_uniform_set == p_other.material_uniform_set && param_revision == p_other.param_revision &&
						transform == p_other.transform && lod == p_other.lod && double_sided == p_other.double_sided &&
						mirror == p_other.mirror && non_uniform_scale == p_other.non_uniform_scale;
			}
		};
		LocalVector<SceneState::ShadowPass> cascades;
		LocalVector<Caster> casters;
		RendererRD::MaterialStorage::Samplers samplers;
		RID atlas;
		Size2i size;
		uint64_t epoch = 0;
		uint64_t frame = 0;
		bool far_leaf_cutout = false;
		bool valid = false;
	} directional_shadow_cache;
	bool _reuse_directional_shadow_atlas(uint32_t p_end, RID p_atlas, Size2i p_size, bool p_far_leaf_cutout, const DirectionalShadowCache::Flora &p_flora);

	struct RenderList {
		LocalVector<GeometryInstanceSurfaceDataCache *> elements;
		LocalVector<RenderElementInfo> element_info;
		bool has_external_surfaces = false;

		struct SortKeyEntry {
			uint32_t bucket_key;
			uint64_t sort_key2;
			uint64_t sort_key1;
			GeometryInstanceSurfaceDataCache *surf;
		};

		struct SortKeyEntryComparator {
			_FORCE_INLINE_ bool operator()(const SortKeyEntry &A, const SortKeyEntry &B) const {
				if (A.bucket_key != B.bucket_key) {
					return A.bucket_key < B.bucket_key;
				}
				return (A.sort_key2 == B.sort_key2) ? (A.sort_key1 < B.sort_key1) : (A.sort_key2 < B.sort_key2);
			}
		};

		LocalVector<SortKeyEntry> sort_scratch;

		void clear() {
			elements.clear();
			element_info.clear();
			has_external_surfaces = false;
		}

		void sort_by_key() {
			sort_by_key_range(0u, elements.size());
		}

		void sort_gbuffer_solid_first();
		void sort_shadow_range(uint32_t p_from, uint32_t p_size);

		void sort_by_key_range(uint32_t p_from, uint32_t p_size) {
			if (p_size <= 1u) {
				return;
			}
			sort_scratch.resize(p_size);
			GeometryInstanceSurfaceDataCache **elems = elements.ptr() + p_from;
			SortKeyEntry *entries = sort_scratch.ptr();
			for (uint32_t i = 0u; i < p_size; i++) {
				GeometryInstanceSurfaceDataCache *s = elems[i];
				entries[i] = { 0u, s->sort.sort_key2, s->sort.sort_key1, s };
			}
			SortArray<SortKeyEntry, SortKeyEntryComparator> sorter;
			sorter.sort(entries, p_size);
			for (uint32_t i = 0u; i < p_size; i++) {
				elems[i] = entries[i].surf;
			}
		}

		struct SortByReverseDepthAndPriority {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				return (A->sort.priority == B->sort.priority) ? (A->owner->depth > B->owner->depth) : (A->sort.priority < B->sort.priority);
			}
		};

		void sort_by_reverse_depth_and_priority() {
			SortArray<GeometryInstanceSurfaceDataCache *, SortByReverseDepthAndPriority> sorter;
			sorter.sort(elements.ptr(), elements.size());
		}

		_FORCE_INLINE_ void add_element(GeometryInstanceSurfaceDataCache *p_element) {
			if (unlikely(p_element->external_surface_index != UINT32_MAX)) {
				has_external_surfaces = true;
			}
			elements.push_back(p_element);
		}
	};

	struct RenderElementInfo {
		union {
			struct {
				uint32_t lod_index : 8;
				uint32_t uses_lightmap : 1;
				uint32_t omni_lights : 2;
				uint32_t spot_lights : 2;
				uint32_t area_lights : 2;
				uint32_t has_local_lights : 1;
				uint32_t has_decals : 1;
				uint32_t reserved : 15;
			};
			uint32_t value;
		};
	};

	static_assert(std::is_trivially_destructible_v<RenderElementInfo>);
	static_assert(std::is_trivially_constructible_v<RenderElementInfo>);

	void _queue_gbuffer_pipelines(RenderListParameters *p_params);
	template <PassMode p_pass_mode, bool p_prepare = false>
	_FORCE_INLINE_ void _render_list_template(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element);
	void _render_list(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element);
	void _render_list_with_draw_list(RenderListParameters *p_params, RID p_framebuffer, BitField<RD::DrawFlags> p_clear_colors = RD::DRAW_DEFAULT_ALL, const Vector<Color> &p_clear_color_values = Vector<Color>(), float p_clear_depth_value = 0.0f, uint32_t p_clear_stencil_value = 0, const Rect2 &p_region = Rect2(), const RenderDataRD *p_color_render_data = nullptr);

	RenderList render_list[RENDER_LIST_MAX];

	uint64_t caster_visit_counter = 1;
	LocalVector<ZBinLightGrid::LightEntry> scratch_zbin_entries;
	Transform3D zbin_view;
	real_t _max_opaque_distance(const Vector3 &p_eye, real_t p_limit) const;
	void _group_water_draws(LocalVector<WaterDraw> &r_draws, const RenderListParameters &p_params, Size2i p_size) const;
	bool _water_has_local_lights(const GeometryInstanceSurfaceDataCache *p_surface, const RenderListParameters *p_params) const;
	PagedArrayPool<RenderGeometryInstance *> scratch_page_pool;

protected:
	virtual void _update_shader_quality_settings() override;

	virtual RD::DataFormat _render_buffers_get_preferred_color_format() override;
	virtual bool _render_buffers_can_be_storage() override;

	virtual RID _render_buffers_get_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;
	virtual RID _render_buffers_get_particle_collision_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;
	virtual RID _render_buffers_get_velocity_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	virtual void environment_set_ssao_quality(RSE::EnvironmentSSAOQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override {}
	virtual void environment_set_ssil_quality(RSE::EnvironmentSSILQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override {}
	virtual void environment_set_ssr_half_size(bool p_half_size) override {}
	virtual void environment_set_ssr_roughness_quality(RSE::EnvironmentSSRRoughnessQuality p_quality) override {}

	virtual void sub_surface_scattering_set_quality(RSE::SubSurfaceScatteringQuality p_quality) override {}
	virtual void sub_surface_scattering_set_scale(float p_scale, float p_depth_scale) override {}

	class GeometryInstanceAngeUnified;
	LocalVector<GeometryInstanceAngeUnified *> scratch_skinned_instances;

	enum {
		INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT = 1 << 2,
		INSTANCE_DATA_FLAGS_DYNAMIC = 1 << 3,
		INSTANCE_DATA_FLAGS_NON_UNIFORM_SCALE = 1 << 4,
		INSTANCE_DATA_FLAG_USE_GI_BUFFERS = 1 << 5,
		INSTANCE_DATA_FLAG_USE_SDFGI = 1 << 6,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE = 1 << 7,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP = 1 << 8,
		INSTANCE_DATA_FLAG_USE_SH_LIGHTMAP = 1 << 9,
		INSTANCE_DATA_FLAG_USE_VOXEL_GI = 1 << 10,
		INSTANCE_DATA_FLAG_PARTICLES = 1 << 11,
		INSTANCE_DATA_FLAG_MULTIMESH = 1 << 12,
		INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D = 1 << 13,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR = 1 << 14,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA = 1 << 15,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_SHIFT = 16,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_MASK = 0xFF,
	};

	struct GeometryInstanceLightmapSH {
		Color sh[9];
	};

	struct GeometryInstanceSurfaceDataCache {
#ifdef ANDROID_ENABLED
		uint64_t qa_created_frame = 0;
#endif
		enum {
			FLAG_PASS_DEPTH = 1,
			FLAG_PASS_OPAQUE = 2,
			FLAG_PASS_ALPHA = 4,
			FLAG_PASS_SHADOW = 8,
			FLAG_PASS_CUSTOM_FORWARD = 16,
			FLAG_USES_SHARED_SHADOW_MATERIAL = 128,
			FLAG_USES_SUBSURFACE_SCATTERING = 2048,
			FLAG_USES_SCREEN_TEXTURE = 4096,
			FLAG_USES_DEPTH_TEXTURE = 8192,
			FLAG_USES_NORMAL_TEXTURE = 16384,
			FLAG_USES_DOUBLE_SIDED_SHADOWS = 32768,
			FLAG_USES_PARTICLE_TRAILS = 65536,
			FLAG_USES_STENCIL = 131072,
			FLAG_USES_LATE_ZS = 262144,
			FLAG_USES_LINEAR_HIZ = 524288,
		};

		union {
			struct {
				uint64_t sort_key1;
				uint64_t sort_key2;
			};
			struct {
				uint64_t lod_index : 8;
				uint64_t uses_lightmap : 1;
				uint64_t pad : 3;

				uint64_t depth_layer : 4;
				uint64_t surface_index : 8;
				uint64_t geometry_id : 32;
				uint64_t material_id_hi : 8;

				uint64_t material_id_lo : 24;
				uint64_t shader_id : 32;
				uint64_t priority : 8;
			};
		} sort;

		RSE::PrimitiveType primitive = RSE::PRIMITIVE_MAX;
		uint32_t flags = 0;
		uint32_t surface_index = 0;
		uint32_t external_surface_index = UINT32_MAX;
		RendererRD::ExternalSurfaceSelection external_surface;

		void *surface = nullptr;
		RID material_uniform_set;
		SceneShaderAngeUnified::ShaderData *shader = nullptr;
		SceneShaderAngeUnified::MaterialData *material = nullptr;
		uint64_t material_generation = 0;

		void *surface_shadow = nullptr;
		RID material_uniform_set_shadow;
		SceneShaderAngeUnified::ShaderData *shader_shadow = nullptr;

		AABB compressed_aabb = AABB(Vector3(0, 0, 0), Vector3(1, 1, 1));
		Vector4 compressed_uv_scale;
		struct VertexArrayCache {
			uint64_t input_mask = 0;
			uint8_t flags = 0; // bit 0 = valid, bit 1 = motion_vectors, bit 2 = emulate_point_size
			RID vertex_array_rd;
			RD::VertexFormatID vertex_format = -1;
		};
		mutable VertexArrayCache va_cache[2]; // 0 = main surface, 1 = shadow surface

		struct PsoCache {
			uint32_t pipeline_version = 0;
			SceneShaderAngeUnified::ShaderData *shader = nullptr;
			SceneShaderAngeUnified::ShaderData::PipelineKey key;
			RID pipeline;
			bool valid = false;
		};
		mutable uint32_t fused_hash = 0, fused_generation = UINT32_MAX;
		mutable PsoCache pso_cache[2]; // 0 = main pass, 1 = shadow pass (specialized PSOs only)

		GeometryInstanceSurfaceDataCache *next = nullptr;
		GeometryInstanceAngeUnified *owner = nullptr;

		SelfList<GeometryInstanceSurfaceDataCache> compilation_dirty_element;
		SelfList<GeometryInstanceSurfaceDataCache> compilation_all_element;

		GeometryInstanceSurfaceDataCache() :
				compilation_dirty_element(this), compilation_all_element(this) {}
	};

	class GeometryInstanceAngeUnified : public RenderGeometryInstanceBase {
	public:
		RID transforms_uniform_set;
		uint32_t receiver_mask_slot = 0;
		bool use_projector = false;
		bool use_soft_shadow = false;
		bool store_transform_cache = true;
		uint32_t instance_count = 0;
		uint32_t trail_steps = 1;

		uint64_t shadow_revision = 0;
		mutable uint64_t dir_shadow_hash_cache = 0;
		mutable uint64_t dir_shadow_hash_rev = UINT64_MAX;
		mutable uint64_t dir_shadow_hash_epochs = 0;
		mutable uint64_t dir_shadow_hash_meta = 0;
		mutable Vector3 dir_shadow_hash_lod_origin;
		mutable float dir_shadow_hash_lod_mult = -1.0f;
		mutable float dir_shadow_hash_lod_thresh = -1.0f;
		mutable uint8_t dir_shadow_hash_flags = 0; // bit 0: valid, bit 1: static_eligible, bit 2: has_lod, bit 3: has_param_ver, bit 4: uses_vertex_shadow
		mutable uint8_t dir_static_cascade_mask = 0; // bit i: rendered into directional_shadow.static_depth cascade i
		uint64_t prev_transform_change_frame = UINT_MAX;
		bool prev_transform_dirty = false;
		Transform3D prev_transform;
		float transform_3x4[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		float prev_transform_3x4[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		uint64_t pvsc_visit_tag = 0;
		uint64_t voxel_revision = 0;

		uint32_t gi_offset_cache = 0;
		RID lightmap_instance;
		Rect2 lightmap_uv_scale;
		uint32_t lightmap_slice_index = 0;
		GeometryInstanceLightmapSH *lightmap_sh = nullptr;

		uint32_t reflection_probe_count = 0;
		RendererRD::ForwardID reflection_probes[MAX_RDL_CULL];
		uint32_t omni_light_count = 0;
		RendererRD::ForwardID omni_lights[MAX_RDL_CULL];
		uint32_t spot_light_count = 0;
		RendererRD::ForwardID spot_lights[MAX_RDL_CULL];
		uint32_t area_light_count = 0;
		RendererRD::ForwardID area_lights[MAX_RDL_CULL];
		uint32_t decals_count = 0;
		RendererRD::ForwardID decals[MAX_RDL_CULL];

		GeometryInstanceSurfaceDataCache *surface_caches = nullptr;
		SelfList<GeometryInstanceAngeUnified> dirty_list_element;

		GeometryInstanceAngeUnified() :
				dirty_list_element(this) {}

		virtual void _mark_dirty() override;
		virtual bool may_contribute_to_rsm() const override;
		virtual bool may_contribute_to_voxel() const override;
		virtual bool on_static_shadow_invalidated() override {
			if (dir_static_cascade_mask != 0) {
				dir_static_cascade_mask = 0;
				return true;
			}
			return false;
		}

		virtual void set_transform(const Transform3D &p_transform, const AABB &p_aabb, const AABB &p_transformed_aabb) override;
		virtual void set_use_lightmap(RID p_lightmap_instance, const Rect2 &p_lightmap_uv_scale, int p_lightmap_slice_index) override;
		virtual void set_lightmap_capture(const Color *p_sh9) override;

		virtual bool can_ignore_zero_emission_lights() const override;
		virtual void clear_light_instances() override;
		virtual void pair_light_instance(const RID p_light_instance, RSE::LightType light_type, uint32_t placement_idx) override;
		virtual void pair_reflection_probe_instances(const RID *p_reflection_probe_instances, uint32_t p_reflection_probe_instance_count) override;
		virtual void pair_decal_instances(const RID *p_decal_instances, uint32_t p_decal_instance_count) override;
		virtual void pair_voxel_gi_instances(const RID *p_voxel_gi_instances, uint32_t p_voxel_gi_instance_count) override {}

		virtual void set_softshadow_projector_pairing(bool p_softshadow, bool p_projector) override;
	};

	virtual uint32_t get_max_lights_total() override;
	virtual uint32_t get_max_lights_per_mesh() override;

	virtual void _render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) override;
	virtual void _render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region, float p_exposure_normalization) override;
	virtual void _render_uv2(const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) override;
	virtual void _render_sdfgi(Ref<RenderSceneBuffersRD> p_render_buffers, const Vector3i &p_from, const Vector3i &p_size, const AABB &p_bounds, const PagedArray<RenderGeometryInstance *> &p_instances, const RID &p_albedo_texture, const RID &p_emission_texture, const RID &p_emission_aniso_texture, const RID &p_geom_facing_texture, float p_exposure_normalization) override;
	virtual void _render_particle_collider_heightfield(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances) override;
	virtual Error _render_particle_collider_heightfield_checked(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances, RendererRD::HeightCaptureCheckedSink &r_sink) override;

	class ForwardIDStorageUnified : public RendererRD::ForwardIDStorage {
	public:
		struct ForwardIDAllocator {
			LocalVector<bool> allocations;
			LocalVector<uint32_t> map;
			LocalVector<uint64_t> last_pass;
		};

		uint64_t light_pass = 0;
		ForwardIDAllocator forward_id_allocators[RendererRD::FORWARD_ID_MAX];

		virtual RendererRD::ForwardID allocate_forward_id(RendererRD::ForwardIDType p_type) override;
		virtual void free_forward_id(RendererRD::ForwardIDType p_type, RendererRD::ForwardID p_id) override;
		virtual void map_forward_id(RendererRD::ForwardIDType p_type, RendererRD::ForwardID p_id, uint32_t p_index, uint64_t p_last_pass) override;
		virtual bool uses_forward_ids() const override { return true; }
	};

	ForwardIDStorageUnified *forward_id_storage_unified = nullptr;

	void fill_push_constant_instance_indices(SceneState::InstanceData *p_instance_data, const GeometryInstanceSurfaceDataCache *p_surface, RenderElementInfo &r_info, uint64_t p_current_frame, bool p_gbuffer_only = false);

	virtual RendererRD::ForwardIDStorage *create_forward_id_storage() override {
		forward_id_storage_unified = memnew(ForwardIDStorageUnified);
		return forward_id_storage_unified;
	}

	struct ForwardIDByMapSort {
		uint32_t map;
		RendererRD::ForwardID forward_id;
		bool operator<(const ForwardIDByMapSort &p_sort) const {
			return map > p_sort.map;
		}
	};

public:
	Error external_pipeline_prepare(const RendererRD::ExternalSurfaceSelection &p_surface, RendererRD::ExternalPipelinePreparation &r_preparation);
	Error external_pipeline_prepare_for_view(const RendererRD::ExternalSurfaceSelection &, const RendererRD::ExternalPacketViewLease &, const RendererRD::ExternalPacketPipelineRequest &, const RendererRD::ExternalPipelinePreparation *&, bool p_pre_list = false);

	RID fog_terrain_texture(const RenderSceneBuffersRD *p_buffers) const;
	static RenderAngeUnified *get_singleton() { return singleton; }
	Dictionary spatial_prewarm_step(const Array &p_requests);

	virtual RID reflection_probe_create_framebuffer(RID p_color, RID p_depth) override;

	virtual AABB get_world_probe_region(const Ref<RenderSceneBuffers> &p_buffers, RID p_scenario, RID p_environment, uint32_t p_layers, const Vector3 &p_camera) override;
	virtual void sdfgi_update(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, const Vector3 &p_world_position) override {}
	virtual int sdfgi_get_pending_region_count(const Ref<RenderSceneBuffers> &p_render_buffers) const override { return 0; }
	virtual AABB sdfgi_get_pending_region_bounds(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override { return AABB(); }
	virtual uint32_t sdfgi_get_pending_region_cascade(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override { return 0; }

	static void _geometry_instance_dependency_changed(Dependency::DependencyChangedNotification p_notification, DependencyTracker *p_tracker);
	static void _geometry_instance_dependency_deleted(const RID &p_dependency, DependencyTracker *p_tracker);

	SelfList<GeometryInstanceAngeUnified>::List geometry_instance_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_all_list;

	PagedAllocator<GeometryInstanceAngeUnified> geometry_instance_alloc;
	PagedAllocator<GeometryInstanceSurfaceDataCache> geometry_instance_surface_alloc;
	PagedAllocator<GeometryInstanceLightmapSH> geometry_instance_lightmap_sh;

	struct SurfacePipelineData {
		void *mesh_surface = nullptr;
		void *mesh_surface_shadow = nullptr;
		SceneShaderAngeUnified::ShaderData *shader = nullptr;
		SceneShaderAngeUnified::ShaderData *shader_shadow = nullptr;
		bool instanced = false;
		bool uses_opaque = false;
		bool uses_custom_forward = false;
		bool uses_transparent = false;
		bool uses_depth = false;
		bool can_use_lightmap = false;
	};

	struct GlobalPipelineData {
		union {
			uint32_t key;
			struct {
				uint32_t texture_samples : 3;
				uint32_t target_samples : 3;
				uint32_t use_reflection_probes : 1;
				uint32_t use_lightmaps : 1;
				uint32_t use_multiview : 1;
				uint32_t use_16_bit_shadows : 1;
				uint32_t use_32_bit_shadows : 1;
				uint32_t use_shadow_cubemaps : 1;
				uint32_t use_shadow_dual_paraboloid : 1;
			};
		};
	};

	GlobalPipelineData global_pipeline_data_compiled = {};
	GlobalPipelineData global_pipeline_data_required = {};

	typedef Pair<SceneShaderAngeUnified::ShaderData *, SceneShaderAngeUnified::ShaderData::PipelineKey> ShaderPipelinePair;

	void _update_global_pipeline_data_requirements_from_project();
	void _update_global_pipeline_data_requirements_from_light_storage();
	void _geometry_instance_add_surface_with_material(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, SceneShaderAngeUnified::MaterialData *p_material, uint32_t p_material_id, uint32_t p_shader_id, RID p_mesh, RendererRD::ExternalSurfaceSelection *p_external = nullptr);
	void _geometry_instance_add_surface_with_material_chain(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, SceneShaderAngeUnified::MaterialData *p_material, RID p_mat_src, RID p_mesh);
	void _geometry_instance_add_surface(GeometryInstanceAngeUnified *ginstance, uint32_t p_surface, RID p_material, RID p_mesh);
	GeometryInstanceSurfaceDataCache *_collect_generated_slot_surfaces(GeometryInstanceAngeUnified *, const RenderDataRD &, LocalVector<GeometryInstanceSurfaceDataCache *> &, bool p_allow_adopted_replay = false, bool p_defer_transparent_replay = false);
	void _append_late_generated_alpha_surfaces(const RenderDataRD *p_render_data, LocalVector<GeometryInstanceSurfaceDataCache *> &r_generated_surfaces);
	void _geometry_instance_update(RenderGeometryInstance *p_geometry_instance);
	void _mesh_compile_pipeline_for_surface(SceneShaderAngeUnified::ShaderData *p_shader, void *p_mesh_surface, bool p_instanced_surface, RSE::PipelineSource p_source, SceneShaderAngeUnified::ShaderData::PipelineKey &r_pipeline_key, Vector<ShaderPipelinePair> *r_pipeline_pairs = nullptr);
	void _mesh_compile_pipelines_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, RSE::PipelineSource p_source, Vector<ShaderPipelinePair> *r_pipeline_pairs = nullptr);
	void _mesh_generate_all_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache, const GlobalPipelineData &p_global);
	void _update_dirty_geometry_instances();
	void _update_dirty_geometry_pipelines();

	struct GlobalSurfaceData {
		bool screen_texture_used = false;
		bool depth_texture_used = false;
	} global_surface_data;

	virtual RenderGeometryInstance *geometry_instance_create(RID p_base) override;
	virtual void geometry_instance_free(RenderGeometryInstance *p_geometry_instance) override;

	virtual uint32_t geometry_instance_get_pair_mask() override;

	virtual void mesh_generate_pipelines(RID p_mesh, bool p_background_compilation) override;
	virtual uint32_t get_pipeline_compilations(RSE::PipelineSource p_source) override;

	virtual void enable_features(BitField<FeatureBits> p_feature_bits) override;
	virtual String get_name() const override;

	virtual bool free(RID p_rid) override;
	virtual void update() override;
	virtual void base_uniforms_changed() override;

	virtual bool is_dynamic_gi_supported() const override;
	virtual bool is_volumetric_supported() const override;
	virtual uint32_t get_max_elements() const override;

	virtual uint32_t get_native_material_recipe_backend() const override { return 3; }
	virtual RID get_native_default_material_3d() const override;
	virtual Error ensure_native_material_recipe_sources_ready() override;
	virtual Error warm_native_material_instance192_shader(RID p_material, RSE::PrimitiveType p_primitive, uint32_t p_allowed_rejections = 0) override;
	virtual Error plan_native_material_recipe(RID p_material, RID p_mesh, uint32_t p_surface, RD::FramebufferFormatID p_actual_format, RendererRD::NativeMaterialRecipeRoster &r_plan, uint32_t p_limit = 256, uint32_t p_allowed_rejections = 0) override;
	virtual Error warm_external_particle_render_pipeline(RID p_material, RID p_mesh, uint32_t p_surface, RendererRD::ExternalOutputConfig::Profile p_profile, uint32_t p_pass_mask) override;
	virtual Error kick_external_particle_render_pipeline_shaders(RID p_material, RID p_mesh, uint32_t p_surface, RendererRD::ExternalOutputConfig::Profile p_profile, uint32_t p_pass_mask) override;

	RendererRD::ParticlesMeshLightSortRD *get_particles_mesh_light_sort_rd() const;
	RendererRD::ParticlesCollisionSceneRD *get_particles_collision_scene_rd() const;

	struct AlphaDrawRun {
		uint32_t start = 0;
		uint32_t count = 0;
		bool use_half_res = false;
	};
	static bool _is_half_res_alpha_surface(const GeometryInstanceSurfaceDataCache *p_el);
	static void plan_order_preserving_alpha_runs(const uint8_t *p_half_flags, uint32_t p_count, uint32_t p_max_half_res_passes, LocalVector<AlphaDrawRun> &r_runs);

	RenderAngeUnified();
	~RenderAngeUnified();
};

} // namespace RendererSceneRenderImplementation
