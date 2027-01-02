#ifdef MODE_WATER_PREPASS
#undef USE_VERTEX_LIGHTING
#endif
#define M_PI 3.14159265359
#define MAX_VIEWS 2

#include "../decal_data_inc.glsl"
#include "../oct_inc.glsl"
#include "../scene_data_inc.glsl"

#if !defined(MODE_RENDER_DEPTH) || defined(MODE_RENDER_MATERIAL) || defined(MODE_RSM)
#define ANGE_SHADE_NORMALS_ACTIVE
#endif

#if defined(ANGE_SHADE_NORMALS_ACTIVE) || defined(TANGENT_USED) || defined(MODE_VOXEL_CAPTURE)
#ifndef NORMAL_USED
#define NORMAL_USED
#endif
#endif

#if defined(TANGENT_USED) || (defined(ANGE_SHADE_NORMALS_ACTIVE) && (defined(NORMAL_MAP_USED) || defined(BENT_NORMAL_MAP_USED) || defined(LIGHT_ANISOTROPY_USED)))
#define ANGE_TANGENT_FRAME_ACTIVE
#endif

#define USING_MOBILE_RENDERER

#ifndef ANGE_TILE_LIGHTING_PASS
layout(push_constant, std430) uniform DrawCall {
	uint uv_offset_or_receiver_slot;
	uint instance_index;
	uint multimesh_motion_vectors_current_offset;
	uint multimesh_motion_vectors_previous_offset;
#ifdef UBERSHADER
	uint sc_packed_0;
	uint sc_packed_1;
	float sc_packed_2;
	uint uc_packed_0;
#endif
}
draw_call;
#endif

/* Specialization Constants */

#if defined(UBERSHADER) && !defined(ANGE_TILE_LIGHTING_PASS)

#define POLYGON_CULL_DISABLED 0
#define POLYGON_CULL_FRONT 1
#define POLYGON_CULL_BACK 2

uint sc_packed_0() {
	return draw_call.sc_packed_0;
}

uint sc_packed_1() {
	return draw_call.sc_packed_1;
}

float sc_packed_2() {
	return draw_call.sc_packed_2;
}

uint uc_cull_mode() {
	return (draw_call.uc_packed_0 >> 0) & 3U;
}

#else

layout(constant_id = 0) const uint pso_sc_packed_0 = 0;
layout(constant_id = 1) const uint pso_sc_packed_1 = 0;
layout(constant_id = 2) const float pso_sc_packed_2 = 1.0;

uint sc_packed_0() {
	return pso_sc_packed_0;
}

uint sc_packed_1() {
	return pso_sc_packed_1;
}

float sc_packed_2() {
	return pso_sc_packed_2;
}

#endif

bool sc_tile_area_shadows() {
	return ((sc_packed_0() >> 19) & 1U) != 0;
}

bool sc_use_light_projector() {
	return ((sc_packed_0() >> 0) & 1U) != 0;
}

bool sc_use_light_soft_shadows() {
	return ((sc_packed_0() >> 1) & 1U) != 0;
}

bool sc_use_directional_soft_shadows() {
	return ((sc_packed_0() >> 2) & 1U) != 0;
}

bool sc_decal_use_mipmaps() {
	return ((sc_packed_0() >> 3) & 1U) != 0;
}

bool sc_projector_use_mipmaps() {
	return ((sc_packed_0() >> 4) & 1U) != 0;
}

bool sc_disable_fog() {
	return ((sc_packed_0() >> 5) & 1U) != 0;
}

bool sc_use_depth_fog() {
	return ((sc_packed_0() >> 6) & 1U) != 0;
}

bool sc_use_fog_aerial_perspective() {
	return ((sc_packed_0() >> 7) & 1U) != 0;
}

bool sc_use_fog_sun_scatter() {
	return ((sc_packed_0() >> 8) & 1U) != 0;
}

bool sc_use_fog_height_density() {
	return ((sc_packed_0() >> 9) & 1U) != 0;
}

bool sc_use_lightmap_bicubic_filter() {
	return ((sc_packed_0() >> 10) & 1U) != 0;
}

bool sc_use_material_debanding() {
	return ((sc_packed_0() >> 11) & 1U) != 0;
}

bool sc_multimesh() {
	return ((sc_packed_0() >> 12) & 1U) != 0;
}

bool sc_multimesh_format_2d() {
	return ((sc_packed_0() >> 13) & 1U) != 0;
}

bool sc_multimesh_has_color() {
	return ((sc_packed_0() >> 14) & 1U) != 0;
}

bool sc_multimesh_has_custom_data() {
	return ((sc_packed_0() >> 15) & 1U) != 0;
}

bool sc_scene_use_ambient_cubemap() {
	return ((sc_packed_0() >> 16) & 1U) != 0;
}

bool sc_scene_use_reflection_cubemap() {
	return ((sc_packed_0() >> 17) & 1U) != 0;
}

bool sc_scene_roughness_limiter_enabled() {
	return ((sc_packed_0() >> 18) & 1U) != 0;
}

bool sc_material_feedback() {
	return ((sc_packed_0() >> 19) & 1U) != 0;
}

uint sc_soft_shadow_samples() {
	return (sc_packed_0() >> 20) & 63U;
}

uint sc_penumbra_shadow_samples() {
	return (sc_packed_0() >> 26) & 63U;
}

uint sc_directional_soft_shadow_samples() {
	return (sc_packed_1() >> 0) & 63U;
}

uint sc_directional_penumbra_shadow_samples() {
	return (sc_packed_1() >> 6) & 63U;
}

#define SHADER_COUNT_NONE 0
#define SHADER_COUNT_SINGLE 1
#define SHADER_COUNT_MULTIPLE 2

uint option_to_count(uint option, uint bound) {
	switch (option) {
		case SHADER_COUNT_NONE:
			return 0;
		case SHADER_COUNT_SINGLE:
			return 1;
		case SHADER_COUNT_MULTIPLE:
			return bound;
	}
	return 0;
}

uint sc_omni_lights(uint bound) {
	uint option = (sc_packed_1() >> 12) & 3U;
	return option_to_count(option, bound);
}

bool sc_omni_light_shadows() {
	return true;
}

uint sc_spot_lights(uint bound) {
	uint option = (sc_packed_1() >> 14) & 3U;
	return option_to_count(option, bound);
}

bool sc_spot_light_shadows() {
	return true;
}

uint sc_area_lights(uint bound) {
	uint option = (sc_packed_1() >> 16) & 3U;
	return option_to_count(option, bound);
}

uint sc_reflection_probes(uint bound) {
	uint option = (sc_packed_1() >> 18) & 3U;
	return option_to_count(option, bound);
}

uint sc_directional_lights(uint bound) {
	uint option = (sc_packed_1() >> 20) & 3U;
	return option_to_count(option, bound);
}

uint sc_decals(uint bound) {
	if (((sc_packed_1() >> 22) & 1U) != 0) {
		return bound;
	} else {
		return 0;
	}
}

bool sc_directional_light_blend_split(uint i) {
	return ((sc_packed_1() >> (23 + i)) & 1U) != 0;
}

bool sc_at_most_two_shadow_cascades() {
	return ((sc_packed_1() >> 31) & 1U) != 0;
}

half sc_luminance_multiplier() {
	return half(sc_packed_2());
}

layout(constant_id = 3) const bool sc_emulate_point_size = false;

#ifdef POINT_SIZE_USED
#define VERTEX_INDEX (sc_emulate_point_size ? gl_InstanceIndex : gl_VertexIndex)
#define INSTANCE_INDEX (sc_emulate_point_size ? (gl_VertexIndex / 6) : gl_InstanceIndex)
#else
#define VERTEX_INDEX gl_VertexIndex
#define INSTANCE_INDEX gl_InstanceIndex
#endif

// True HDR float B10G11R11F / RGBA16F radiance buffers need no LDR 2x scaling.
#define REFLECTION_MULTIPLIER half(1.0)

// Unified G-Buffer Shading Models & Flags (matches ange_unified_types.h 1:1):
#define ANGE_SHADING_STANDARD_PBR 0u
#define ANGE_SHADING_TWO_SIDED_FOLIAGE 1u
#define ANGE_SHADING_CLEARCOAT 2u
#define ANGE_SHADING_CHARACTER 3u

#define ANGE_GBUF_FLAG_VALID (1u << 0)
#define ANGE_GBUF_FLAG_SHADOWS_DISABLED (1u << 1)
#define ANGE_GBUF_FLAG_AMBIENT_DISABLED (1u << 2)
#define ANGE_GBUF_FLAG_FOG_DISABLED (1u << 3)
#define ANGE_GBUF_FLAG_SPECULAR_OCCLUSION_DISABLED (1u << 4)
#define ANGE_GBUF_FLAG_THIN_GEOMETRY (1u << 5)

#include "unified_params_inc.glsl"

/* Set 0: Base Pass */

#include "../light_data_inc.glsl"

layout(set = 0, binding = 2) uniform sampler shadow_sampler;

#define INSTANCE_FLAGS_DYNAMIC (1 << 3)
#define INSTANCE_FLAGS_NON_UNIFORM_SCALE (1 << 4)
#define INSTANCE_FLAGS_USE_GI_BUFFERS (1 << 5)
#define INSTANCE_FLAGS_USE_SDFGI (1 << 6)
#define INSTANCE_FLAGS_USE_LIGHTMAP_CAPTURE (1 << 7)
#define INSTANCE_FLAGS_USE_LIGHTMAP (1 << 8)
#define INSTANCE_FLAGS_USE_SH_LIGHTMAP (1 << 9)
#define INSTANCE_FLAGS_USE_VOXEL_GI (1 << 10)
#define INSTANCE_FLAGS_PARTICLES (1 << 11)
#define INSTANCE_FLAGS_PARTICLE_TRAIL_SHIFT 16
#define INSTANCE_FLAGS_PARTICLE_TRAIL_MASK 0xFF

layout(set = 0, binding = 3, std430) restrict readonly buffer OmniLights {
	LightData data[];
}
omni_lights;

layout(set = 0, binding = 4, std430) restrict readonly buffer SpotLights {
	LightData data[];
}
spot_lights;

layout(set = 0, binding = 5, std430) restrict readonly buffer AreaLights {
	LightData data[];
}
area_lights;

layout(set = 0, binding = 6, std430) restrict readonly buffer ReflectionProbeData {
	ReflectionData data[];
}
reflections;

layout(set = 0, binding = 7, std140) uniform DirectionalLights {
	DirectionalLightData data[MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS];
}
directional_lights;

#define LIGHTMAP_FLAG_USE_DIRECTION 1
#define LIGHTMAP_FLAG_USE_SPECULAR_DIRECTION 2

#define LIGHTMAP_SHADOWMASK_MODE_NONE 0
#define LIGHTMAP_SHADOWMASK_MODE_REPLACE 1
#define LIGHTMAP_SHADOWMASK_MODE_OVERLAY 2
#define LIGHTMAP_SHADOWMASK_MODE_ONLY 3

struct Lightmap {
	mat3x4 normal_xform_and_specular_intensity;
	vec2 light_texture_size;
	float exposure_normalization;
	uint flags;
};

layout(set = 0, binding = 8, std140) restrict readonly buffer Lightmaps {
	Lightmap data[];
}
lightmaps;

struct LightmapCapture {
	vec4 sh[9];
};

layout(set = 0, binding = 9, std140) restrict readonly buffer LightmapCaptures {
	LightmapCapture data[];
}
lightmap_captures;

layout(set = 0, binding = 10) uniform texture2D decal_atlas;
layout(set = 0, binding = 11) uniform texture2D decal_atlas_srgb;

layout(set = 0, binding = 12, std430) restrict readonly buffer Decals {
	DecalData data[];
}
decals;

layout(set = 0, binding = 13, std430) restrict readonly buffer GlobalShaderUniformData {
	vec4 data[];
}
global_shader_uniforms;

layout(set = 0, binding = 14) uniform sampler DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP;
layout(set = 1, binding = 57) uniform texture2DArray scene_pre_exposure;
float view_pre_exposure(int eye) {
#ifdef USE_MULTIVIEW
	int layers = textureSize(sampler2DArray(scene_pre_exposure, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), 0).z;
	return texelFetch(sampler2DArray(scene_pre_exposure, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), ivec3(0, 0, min(eye, layers - 1)), 0).r;
#else
	return texelFetch(sampler2DArray(scene_pre_exposure, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), ivec3(0, 0, 0), 0).r;
#endif
}

layout(set = 0, binding = 15) uniform texture2D ltc_lut1;
layout(set = 0, binding = 16) uniform texture2D ltc_lut2;
layout(set = 0, binding = 17) uniform texture2D area_light_atlas;
layout(set = 0, binding = 18) uniform texture2D kulla_conty_lut;
layout(set = 0, binding = 19) uniform texture2D water_absorption_lut;
layout(set = 0, binding = 20) uniform texture2D water_detail_atlas;
layout(set = 0, binding = 21) uniform texture2D water_rain_flipbook;
layout(set = 0, binding = 22) uniform texture2D water_breaker_lut;

/* Set 1: Render Pass */

layout(set = 1, binding = 0, std140) uniform SceneDataBlock {
	SceneData data;
	SceneData prev_data;
}
scene_data_block;

struct InstanceData {
	highp mat3x4 transform;
	vec4 compressed_aabb_position_pad;
	vec3 compressed_aabb_size_pad;
	uint material_feedback_index;
	vec4 uv_scale;
	uint flags;
	uint instance_uniforms_ofs;
	uint gi_offset;
	uint layer_mask;
	highp mat3x4 prev_transform;

	vec4 lightmap_uv_scale;
	uvec2 reflection_probes;
	uvec2 omni_lights;
	uvec2 spot_lights;
	uvec2 area_lights;
	uvec2 decals;
	float material_reactive;
	uint padding;
#ifdef USE_DOUBLE_PRECISION
	vec4 model_precision;
	vec4 prev_model_precision;
#endif
};

layout(set = 1, binding = 1, std430) buffer restrict readonly InstanceDataBuffer {
	InstanceData data[];
}
instances;

#ifdef USE_RADIANCE_OCTMAP_ARRAY
layout(set = 1, binding = 2) uniform texture2DArray radiance_octmap;
#else
layout(set = 1, binding = 2) uniform texture2D radiance_octmap;
#endif

layout(set = 1, binding = 3) uniform texture2DArray reflection_atlas;
layout(set = 1, binding = 4) uniform texture2D shadow_atlas;
layout(set = 1, binding = 5) uniform texture2D directional_shadow_atlas;
layout(set = 1, binding = 56) uniform texture2D directional_shadow_minmax;
layout(set = 1, binding = 6) uniform texture2DArray lightmap_textures[MAX_LIGHTMAP_TEXTURES * 2];

#ifdef USE_MULTIVIEW
layout(set = 1, binding = 9) uniform texture2DArray depth_buffer;
layout(set = 1, binding = 10) uniform texture2DArray color_buffer;
layout(set = 1, binding = 55) uniform texture2DArray normal_roughness_buffer;
#define multiviewSampler sampler2DArray
#else
layout(set = 1, binding = 9) uniform texture2D depth_buffer;
layout(set = 1, binding = 10) uniform texture2D color_buffer;
layout(set = 1, binding = 55) uniform texture2D normal_roughness_buffer;
#define multiviewSampler sampler2D
#endif

layout(set = 1, binding = 11) uniform sampler decal_sampler;
layout(set = 1, binding = 12) uniform sampler light_projector_sampler;

layout(set = 1, binding = 13 + 0) uniform sampler SAMPLER_NEAREST_CLAMP;
layout(set = 1, binding = 13 + 1) uniform sampler SAMPLER_LINEAR_CLAMP;
layout(set = 1, binding = 13 + 2) uniform sampler SAMPLER_NEAREST_WITH_MIPMAPS_CLAMP;
layout(set = 1, binding = 13 + 3) uniform sampler SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP;
layout(set = 1, binding = 13 + 4) uniform sampler SAMPLER_NEAREST_WITH_MIPMAPS_ANISOTROPIC_CLAMP;
layout(set = 1, binding = 13 + 5) uniform sampler SAMPLER_LINEAR_WITH_MIPMAPS_ANISOTROPIC_CLAMP;
layout(set = 1, binding = 13 + 6) uniform sampler SAMPLER_NEAREST_REPEAT;
layout(set = 1, binding = 13 + 7) uniform sampler SAMPLER_LINEAR_REPEAT;
layout(set = 1, binding = 13 + 8) uniform sampler SAMPLER_NEAREST_WITH_MIPMAPS_REPEAT;
layout(set = 1, binding = 13 + 9) uniform sampler SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT;
layout(set = 1, binding = 13 + 10) uniform sampler SAMPLER_NEAREST_WITH_MIPMAPS_ANISOTROPIC_REPEAT;
layout(set = 1, binding = 13 + 11) uniform sampler SAMPLER_LINEAR_WITH_MIPMAPS_ANISOTROPIC_REPEAT;

#ifdef TEXTURE_STREAMING
layout(set = 1, binding = 25, std430) buffer restrict MaterialFeedbackBuffer {
	uint data[];
}
material_feedback;
#endif

#ifdef USE_RADIANCE_OCTMAP_ARRAY
layout(set = 1, binding = 26) uniform texture2DArray radiance_octmap_next;
#else
layout(set = 1, binding = 26) uniform texture2D radiance_octmap_next;
#endif

// Keep declarations stage-compatible with the canonical render-pass set.
layout(set = 1, binding = 27) uniform texture3D aerial_perspective_volume;
layout(set = 1, binding = 58) uniform texture2D unified_cloud_plate;
#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && !defined(MODE_GBUFFER) && !defined(MODE_RSM) && defined(USE_VERTEX_LIGHTING)
#define ANGE_VERTEX_LIGHTING
#endif
#if !defined(ANGE_SCENE_VERTEX) || defined(ANGE_VERTEX_LIGHTING)
#define CLOUD_CONTROL scene_data_block.data.air.cloud_shadow_params
#define CLOUD_ORIGIN scene_data_block.data.air.cloud_shadow_origin_and_rect
#define CLOUD_SAMPLE(uv) textureLod(sampler2D(unified_cloud_plate, SAMPLER_LINEAR_REPEAT), uv, 0.0)
#define CLOUD_SIZE textureSize(sampler2D(unified_cloud_plate, SAMPLER_LINEAR_REPEAT), 0)
#include "../directional_cloud_shadow_inc.glsl"
#undef CLOUD_CONTROL
#undef CLOUD_ORIGIN
#undef CLOUD_SIZE
#undef CLOUD_SAMPLE
#endif
#ifdef USE_MULTIVIEW
layout(set = 1, binding = 28) uniform texture3D aerial_perspective_volume_eye1;
#endif

layout(set = 1, binding = 29, std140) uniform AngeUnifiedParamsBlock {
	AngeUnifiedParams data;
}
ange_unified_block;
#define ange_unified ange_unified_block.data

layout(set = 1, binding = 30) uniform texture2D directional_shadow_tiles;

// Disabled features in a reserved component of the clipmap parameters.
// Zero preserves the default path, including reflection-probe capture.
const uint ANGE_NO_SCREEN_AO = 1u;
const uint ANGE_NO_SCREEN_BOUNCE = 2u;
const uint ANGE_NO_SCREEN_BENT = 4u;
const uint ANGE_NO_WORLD_BOUNCE = 8u;
const uint ANGE_NO_VOXEL_VISIBILITY = 16u;
const uint ANGE_NO_CONTACT_SHADOW = 32u;

#ifdef ANGE_TILE_LIGHTING_PASS
// Matches RenderAngeUnified::TileViewFeature.
const uint TILE_DIRECTIONAL_SHADOWS = 1u << 0;
const uint TILE_AREA_TEXTURE = 1u << 1;
const uint TILE_WORLD_REFLECTIONS = 1u << 2;
const uint TILE_NATIVE_HEIGHT_FOG = 1u << 3;
const uint TILE_DIRECTIONAL_LIGHT_SIZE = 1u << 4;
const uint TILE_HAS_FOLIAGE = 1u << 5;
const uint TILE_CONTACT_SHADOWS = 1u << 6;
const uint TILE_CAPSULE_AO = 1u << 7;
const uint TILE_EARLY_STENCIL = 1u << 8;
const uint TILE_HAS_CLEARCOAT = 1u << 9;
const uint TILE_HAS_CHARACTER = 1u << 10;
const uint TILE_AERIAL_PERSPECTIVE = 1u << 11;
const uint TILE_SDSM_ACTIVE = 1u << 12;
const uint TILE_WORLD_GI = 1u << 13;
const uint TILE_VOXEL_LOBE_C0 = 1u << 14;
const uint TILE_SCREEN_GI = 1u << 15;
const uint TILE_SKY_CAPTURE_BLEND = 1u << 16;
const uint TILE_NO_DEBUG_DISABLED = 1u << 17;
const uint TILE_WORKING_ACESCG = 1u << 27;
const uint TILE_OMNI_SHADOWS = 1u << 28;
const uint TILE_SPOT_SHADOWS = 1u << 29;
const uint TILE_CHECK_RECEIVER_MASK = 1u << 30;
const uint TILE_DIR_SHADOW_MINMAX = 1u << 31;
const uint TILE_CAMERA_WATER = 1u << 18;
const uint TILE_WATER_RECEIVER = 1u << 19;
const uint TILE_WATER_WAVE_FIELD = 1u << 20;
const uint TILE_WATER_CAUSTIC_CHROMA = 1u << 21;
const uint TILE_PUNCTUAL_SHADOWS = 1u << 22;
const uint TILE_WATER_SHAFTS_PRECOMPUTED = 1u << 23;
const uint TILE_CAMERA_WATER_SUBMERGED = 1u << 24;
const uint TILE_ORTHO_CAMERA = 1u << 25;
const uint TILE_FOG_DEBUG = 1u << 26;
layout(constant_id = 4) const uint tile_view_features = 0x7FFE2Fu;
#ifdef TILE_PASS_DIR
// All 32 tile_view_features bits are assigned. Keep layout independent of color and PCF.
layout(constant_id = 8) const bool tile_short_shadow_atlas = false;
#endif

bool ange_lighting_disabled(uint mask) {
	return ((tile_view_features & TILE_NO_DEBUG_DISABLED) == 0u) && ((uint(ange_unified.gi_cascade_scroll_offset[0].z) & mask) == mask);
}

bool ange_sdsm_active() {
	return (tile_view_features & TILE_SDSM_ACTIVE) != 0u;
}

bool ange_world_gi_enabled() {
	return (tile_view_features & TILE_WORLD_GI) != 0u;
}

bool ange_voxel_lobe_c0_enabled() {
	return (tile_view_features & TILE_VOXEL_LOBE_C0) != 0u;
}

bool ange_screen_gi_enabled() {
	return (tile_view_features & TILE_SCREEN_GI) != 0u;
}

bool ange_sky_capture_blend_enabled() {
	return (tile_view_features & TILE_SKY_CAPTURE_BLEND) != 0u;
}

bool ange_water_wave_field_enabled() {
	return (tile_view_features & TILE_WATER_WAVE_FIELD) != 0u;
}

bool ange_water_caustic_chroma_enabled() {
	return (tile_view_features & TILE_WATER_CAUSTIC_CHROMA) != 0u;
}
#else
#define ANGE_FORWARD_VIEW_FEATURES
// Matches SceneShaderAngeUnified::ForwardViewFeature.
const uint FWD_CAMERA_WATER = 1u << 0;
const uint FWD_CAPSULE_AO = 1u << 1;
const uint FWD_WORLD_GI = 1u << 2;
const uint FWD_VOXEL_LOBE_C0 = 1u << 3;
const uint FWD_SCREEN_GI = 1u << 4;
const uint FWD_WORLD_REFLECTIONS = 1u << 5;
const uint FWD_SDSM_ACTIVE = 1u << 6;
const uint FWD_NO_DEBUG_DISABLED = 1u << 7;
const uint FWD_WATER_RECEIVER = 1u << 8;
const uint FWD_PROBE_VOXEL_FALLBACK = 1u << 9;
const uint FWD_WATER_LAKE_PPR = 1u << 10;
const uint FWD_WATER_REFLECTION = 1u << 11;
const uint FWD_WATER_HIGH_REFL = 1u << 12;
const uint FWD_NATIVE_HEIGHT_FOG = 1u << 13;
const uint FWD_AERIAL_PERSPECTIVE = 1u << 14;
const uint FWD_SKY_CAPTURE_BLEND = 1u << 15;
const uint FWD_WATER_WAVE_FIELD = 1u << 16;
const uint FWD_WATER_CAUSTIC_CHROMA = 1u << 17;
const uint FWD_WATER_REFRACTION_CHROMA = 1u << 18;
const uint FWD_WATER_HIGH_TIER = 1u << 19;
const uint FWD_WATER_WET = 1u << 20;
const uint FWD_PUNCTUAL_SHADOWS = 1u << 21;
const uint FWD_WATER_SHAFTS_PRECOMPUTED = 1u << 22;
#if !defined(UBERSHADER)
layout(constant_id = 7) const uint forward_view_features = 0x3FFF7Fu;
#elif defined(USE_INSTANCE192_OUTPUT) || defined(USE_INDEXED144_VERTEX_INPUT)
// Keep external particle ubershaders lean so Metal/mobile compilers compile
// rapidly without hitting MTLCompilerService complexity limits.
const uint forward_view_features = FWD_NO_DEBUG_DISABLED | FWD_NATIVE_HEIGHT_FOG | FWD_AERIAL_PERSPECTIVE | FWD_SKY_CAPTURE_BLEND | FWD_SDSM_ACTIVE | FWD_PUNCTUAL_SHADOWS;
#else
const uint forward_view_features = 0x3FFF7Fu;
#endif

bool ange_fwd_feature(uint bit) {
	return (forward_view_features & bit) != 0u;
}

vec4 ange_water_tier_flags() {
#ifdef UBERSHADER
	return ange_unified.water_tier_flags;
#else
	return vec4(ange_unified.water_tier_flags.xyz, ange_fwd_feature(FWD_WATER_HIGH_TIER) ? 1.0 : 0.0);
#endif
}

bool ange_lighting_disabled(uint mask) {
	return ((forward_view_features & FWD_NO_DEBUG_DISABLED) == 0u) && ((uint(ange_unified.gi_cascade_scroll_offset[0].z) & mask) == mask);
}

bool ange_sdsm_active() {
	return ange_fwd_feature(FWD_SDSM_ACTIVE) && ange_unified.sdsm_active > 0.5;
}

bool ange_world_gi_enabled() {
	return ange_fwd_feature(FWD_WORLD_GI) && ange_unified.gi_sky_ambient_top.w > 0.5;
}

bool ange_voxel_lobe_c0_enabled() {
	return ange_fwd_feature(FWD_VOXEL_LOBE_C0) && ange_unified.gi_cascade_scroll_offset[0].x > 0.5;
}

bool ange_screen_gi_enabled() {
	return ange_fwd_feature(FWD_SCREEN_GI) && !ange_lighting_disabled(ANGE_NO_SCREEN_AO | ANGE_NO_SCREEN_BOUNCE | ANGE_NO_SCREEN_BENT) && ange_unified.gi_sky_ambient_ground.w > 0.5;
}

bool ange_sky_capture_blend_enabled() {
	return ange_fwd_feature(FWD_SKY_CAPTURE_BLEND);
}

bool ange_water_wave_field_enabled() {
	return ange_fwd_feature(FWD_WATER_WAVE_FIELD);
}

bool ange_water_caustic_chroma_enabled() {
	return ange_fwd_feature(FWD_WATER_CAUSTIC_CHROMA);
}
#endif

layout(set = 1, binding = 32) uniform texture3D gi_irradiance_l0;
layout(set = 1, binding = 33) uniform texture3D gi_direction_l1;
layout(set = 1, binding = 34) uniform texture2D gi_screen_short_range;

layout(set = 1, binding = 35, std430) restrict readonly buffer ZBinLightGridBuffer {
	uint data[];
}
zbin_grid;

layout(set = 1, binding = 59) uniform texture3D near_fog_volume;
layout(set = 1, binding = 60) uniform texture2D near_fog_shafts;
layout(set = 1, binding = 61) uniform texture2D lake_displacement;
layout(set = 1, binding = 62) uniform texture2D lake_normal;
layout(set = 1, binding = 63) uniform texture2D lake_planar;

layout(set = 1, binding = 36) uniform texture2D prev_depth_pyramid;
layout(set = 1, binding = 37) uniform texture2D gi_screen_bent_normal;
layout(set = 1, binding = 39) uniform texture3D gi_world_lobes;
layout(set = 1, binding = 42) uniform texture2D gi_surface_radiance;
#ifdef MODE_WATER_SUBPASS
#ifdef WATER_FRAGMENT_STAGE
layout(input_attachment_index = 0, set = 1, binding = 43) uniform subpassInput water_depth_in;
#endif
#else
layout(set = 1, binding = 43) uniform texture2D water_opaque_depth;
#endif
layout(set = 1, binding = 44) uniform texture2D water_hiz;
layout(set = 1, binding = 45) uniform texture2D water_radiance;
layout(set = 1, binding = 46) uniform texture2D lake_reflection;
layout(set = 1, binding = 47) uniform texture2D water_reflection_resolved;
layout(set = 1, binding = 48) uniform texture2D water_caustics_map;
layout(set = 1, binding = 49) uniform texture2D water_height_grid;
layout(set = 1, binding = 50) uniform texture2DArray water_shafts;
layout(set = 1, binding = 51) uniform texture2D water_scene_color_full;
layout(set = 1, binding = 52) uniform texture2D water_wave_field;
layout(set = 1, binding = 53) uniform texture2D water_reflection_guide;
// The forward, shadow and G-buffer variants share the render-pass layout.
// Its canonical descriptor set is created from the default G-buffer shader.
#if !defined(ANGE_TILE_LIGHTING_PASS) || defined(TILE_WORLD_REFLECTIONS_ENABLED)
#define ANGE_SAMPLE_WORLD_REFLECTION
#include "gi_voxel_common_inc.glsl"
#undef ANGE_SAMPLE_WORLD_REFLECTION
#endif
layout(set = 1, binding = 38) uniform texture2D gi_screen_linear_depth;

#ifndef ANGE_TILE_LIGHTING_PASS
/* Set 2: Skeleton & Instancing */
layout(set = 2, binding = 0, std430) restrict readonly buffer Transforms {
	vec4 data[];
}
transforms;

#if defined(USE_INDEXED144_VERTEX_INPUT) && (defined(MOTION_VECTORS) || defined(MODE_RENDER_MOTION_VECTORS))
#include "../indexed144_history_inc.glsl"
#endif

#ifdef USE_INSTANCE192_OUTPUT
#include "../instance192_inc.glsl"
#define MATERIAL_FRONT_FACING instance192_front_facing(gl_FrontFacing, instance192_interp.y)
#else
#define MATERIAL_FRONT_FACING gl_FrontFacing
#endif
#endif

// 10+10-bit octahedral unit normal packing/unpacking (0.09 deg angular precision).
// L1 normalization is scale-invariant (n / ||n||_1 == (n/||n||_2) / ||n/||n||_2||_1),
// eliminating length(n) + sqrt + divide with algebraically identical output.
vec2 ange_oct_pack_normal(vec3 n) {
	float l1 = abs(n.x) + abs(n.y) + abs(n.z);
	vec3 u = (l1 > 1e-5) ? (n / l1) : vec3(0.0, 0.0, 1.0);
	vec2 oct = (u.z >= 0.0) ? u.xy : ((1.0 - abs(u.yx)) * vec2(u.x >= 0.0 ? 1.0 : -1.0, u.y >= 0.0 ? 1.0 : -1.0));
	return clamp(oct * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

vec3 ange_oct_unpack_normal(vec2 packed_oct) {
	vec2 f = packed_oct * 2.0 - 1.0;
	vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = max(-n.z, 0.0);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	// The unfolded octahedron has L1 norm 1, so dot(n, n) is at least 1/3.
	return n * inversesqrt(dot(n, n));
}

#ifdef HALF_INC_H
hvec2 ange_oct_pack_normal_h(hvec3 n) {
	half l1 = abs(n.x) + abs(n.y) + abs(n.z);
	hvec3 u = (l1 > half(1e-4)) ? (n / l1) : hvec3(0.0, 0.0, 1.0);
	hvec2 oct = (u.z >= half(0.0)) ? u.xy : ((half(1.0) - abs(u.yx)) * hvec2(u.x >= half(0.0) ? half(1.0) : half(-1.0), u.y >= half(0.0) ? half(1.0) : half(-1.0)));
	return clamp(oct * half(0.5) + half(0.5), hvec2(0.0), hvec2(1.0));
}

hvec3 ange_oct_unpack_normal_h(hvec2 packed_oct) {
	hvec2 f = packed_oct * half(2.0) - half(1.0);
	hvec3 n = hvec3(f.x, f.y, half(1.0) - abs(f.x) - abs(f.y));
	half t = max(-n.z, half(0.0));
	n.x += (n.x >= half(0.0)) ? -t : t;
	n.y += (n.y >= half(0.0)) ? -t : t;
	return n * inversesqrt(dot(n, n));
}
#endif

vec4 normal_roughness_compatibility(vec4 packed_value) {
	if (packed_value.a == 0.0) {
		return vec4(0.0);
	}
	vec3 view_normal = ange_oct_unpack_normal(packed_value.rg) * mat3(scene_data_block.data.view_matrix);
	return vec4(normalize(view_normal) * 0.5 + 0.5, packed_value.b);
}

#include "../normal_roughness_gather_inc.glsl"
