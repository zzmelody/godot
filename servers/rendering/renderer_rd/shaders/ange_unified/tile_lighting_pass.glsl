#[vertex]

#version 450

#VERSION_DEFINES

void main() {
	vec2 pos = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#extension GL_EXT_control_flow_attributes : require
#ifdef USE_SUBGROUP_OPS
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable
#extension GL_KHR_shader_subgroup_ballot : enable
#endif

#define ANGE_TILE_LIGHTING_PASS

#if defined(TILE_PASS_FOG) || defined(TILE_PASS_FOG_COMPOSE)
#define TILE_PASS_ANY_FOG
#endif

#include "../half_inc.glsl"
#include "scene_ange_unified_inc.glsl"

#define scene_data scene_data_block.data

#ifdef USE_MULTIVIEW
#extension GL_EXT_multiview : enable
#define ViewIndex gl_ViewIndex
#define current_projection_matrix scene_data.projection_matrix_view[ViewIndex]
#define prev_projection_matrix scene_data_block.prev_data.projection_matrix_view[ViewIndex]
#define inv_projection_matrix scene_data.inv_projection_matrix_view[ViewIndex]
#else
#define ViewIndex 0
#define current_projection_matrix scene_data.projection_matrix
#define prev_projection_matrix scene_data_block.prev_data.projection_matrix
#define inv_projection_matrix scene_data.inv_projection_matrix
#endif

#if defined(TILE_AREA_LIGHTS) && !defined(TILE_PASS_BASE) && !defined(TILE_PASS_SHARP_REFL) && !defined(TILE_PASS_ANY_FOG)
#include "../area_lights_inc.glsl"
#endif
#if !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_DIR)
#if !defined(TILE_NATIVE_FOG) && !defined(TILE_PASS_ANY_FOG)
#define SKY_RADIANCE_SAMPLE_ONLY
#endif
#include "../environment/mobile_fog_transport_inc.glsl"
#undef SKY_RADIANCE_SAMPLE_ONLY
#endif
#if defined(TILE_PASS_ANY_FOG) || (defined(TILE_NATIVE_FOG) && !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_DIR) && !defined(TILE_PASS_INDIRECT))
#include "native_local_fog_inc.glsl"
#endif
#if !defined(TILE_PASS_ANY_FOG)
#if defined(TILE_PASS_DIR) || defined(TILE_PASS_LOCAL)
#define ANGE_GI_SCREEN_AO_ONLY
#endif
#include "gi_sample_inc.glsl"
#ifdef ANGE_GI_SCREEN_AO_ONLY
#undef ANGE_GI_SCREEN_AO_ONLY
#endif
#endif
#if !defined(TILE_PASS_ANY_FOG) && !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_DIR)
#include "local_reflection_inc.glsl"
#endif
#if !defined(TILE_PASS_ANY_FOG)
// Shadow filters use ange_shadow_ign. Both GI draws need capsule AO.
#include "pvsc_sample_inc.glsl"
#endif

layout(early_fragment_tests) in;

#ifndef TILE_PASS_ANY_FOG
vec3 ange_inv_view_point(vec3 p) {
	vec4 r0 = scene_data.inv_view_matrix[0];
	vec4 r1 = scene_data.inv_view_matrix[1];
	vec4 r2 = scene_data.inv_view_matrix[2];
	return vec3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w);
}

vec3 ange_inv_view_dir(vec3 d) {
	return vec3(
			dot(scene_data.inv_view_matrix[0].xyz, d),
			dot(scene_data.inv_view_matrix[1].xyz, d),
			dot(scene_data.inv_view_matrix[2].xyz, d));
}

hvec3 ange_inv_view_dir_h(hvec3 d) {
	return hvec3(
			dot(hvec3(scene_data.inv_view_matrix[0].xyz), d),
			dot(hvec3(scene_data.inv_view_matrix[1].xyz), d),
			dot(hvec3(scene_data.inv_view_matrix[2].xyz), d));
}

hvec3 ange_view_dir_h(hvec3 d) {
	return hvec3(
			dot(hvec3(scene_data.view_matrix[0].xyz), d),
			dot(hvec3(scene_data.view_matrix[1].xyz), d),
			dot(hvec3(scene_data.view_matrix[2].xyz), d));
}
#endif

layout(push_constant, std430) uniform TileReflectionParams {
	uint probe_count;
	uint receiver_masks[4];
}
tile_lighting;

#ifdef TILE_PASS_FOG_COMPOSE
layout(input_attachment_index = 0, set = 2, binding = 0) uniform subpassInput scene_color_in;
layout(input_attachment_index = 1, set = 2, binding = 1) uniform subpassInput gbuf2_in;
layout(input_attachment_index = 2, set = 2, binding = 2) uniform subpassInput gbuf_depth_in;
#else
layout(input_attachment_index = 0, set = 2, binding = 0) uniform subpassInput gbuf0_in;
layout(input_attachment_index = 1, set = 2, binding = 1) uniform subpassInput gbuf1_in;
layout(input_attachment_index = 2, set = 2, binding = 2) uniform subpassInput gbuf2_in;
layout(input_attachment_index = 3, set = 2, binding = 3) uniform subpassInput gbuf_depth_in;
#endif

#ifdef TILE_PASS_FOG
layout(location = 0, index = 0) out vec4 frag_lighting;
layout(location = 0, index = 1) out vec4 frag_transmittance;
#else
layout(location = 0) out vec4 frag_lighting;
#endif
#ifdef TILE_PASS_LOCAL
const vec4 empty_lighting = vec4(0.0, 0.0, 0.0, 1.0);
#else
const vec4 empty_lighting = vec4(0.0);
#endif
#ifdef TILE_LOCAL_MRT
// RenderingDevice requires the full subpass output mask even with writes disabled.
layout(location = 1) out vec4 unused_normal;
#endif

#ifdef EXPORT_NORMAL_ROUGHNESS
layout(location = 1) out vec4 compact_normal;

vec4 ange_compact_normal(hvec3 world_normal, half roughness, uint flags) {
	// Preserve the thin geometry lock hint even for unshaded surfaces.
	half lock_hint = (flags & ANGE_GBUF_FLAG_THIN_GEOMETRY) != 0u ? half(0.5) : half(1.0);
	return vec4(vec2(ange_oct_pack_normal_h(world_normal)), float(roughness), float(lock_hint));
}
#endif

#ifndef TILE_PASS_ANY_FOG
half ange_schlick5_h(half u) {
	half m = clamp(half(1.0) - u, half(0.0), half(1.0));
	half m2 = m * m;
	return m2 * m2 * m;
}

#if !defined(TILE_PASS_SHARP_REFL) && !defined(TILE_PASS_INDIRECT)
float ange_d_ggx_sin2(half sin2_x4096, half ndoth, half alpha) {
	float a = float(ndoth) * float(alpha);
	float denom = max(float(sin2_x4096) * (1.0 / 4096.0) + a * a, 1e-6);
	float k = float(alpha) / denom;
	return min(k * k * (1.0 / M_PI), 65000.0);
}

half ange_v_ggx_hammon_h(half ndotl, half ndotv, half alpha) {
	return clamp(half(0.5) / max(mix(half(2.0) * ndotl * ndotv, ndotl + ndotv, alpha), half(1e-4)), half(0.0), half(65000.0));
}

#ifndef TILE_PASS_BASE
uint ange_tile_base() {
	uvec2 tile_count = ange_unified.capsule_and_zbin_counts.yz;
	uvec2 tile_xy = min(uvec2(gl_FragCoord.xy) >> 4u, tile_count - 1u);
	return 192u + (tile_xy.y * tile_count.x + tile_xy.x) * 4u;
}

float ange_omni_attenuation_sq(float dist_sq, float dist, float inv_range, float decay) {
	float nd2 = dist_sq * (inv_range * inv_range);
	float nd = max(1.0 - nd2 * nd2, 0.0);
	nd *= nd;
	// Keep the original denominators. Squaring the rounded inverse square
	// root can move the result across an FP16 rounding boundary.
	float falloff;
	if (decay == 2.0) {
		falloff = 1.0 / max(dist_sq, 1e-8);
	} else if (decay == 1.0) {
		falloff = 1.0 / max(dist, 0.0001);
	} else {
		falloff = pow(max(dist, 0.0001), -decay);
	}
	return nd * falloff;
}

float ange_omni_attenuation(float dist, float inv_range, float decay) {
	return ange_omni_attenuation_sq(dist * dist, dist, inv_range, decay);
}

// Reversed-Z depth is affine in projected UV on a planar receiver. Project its
// geometric normal into the two transverse axes of the square spotlight frustum.
vec2 ange_spot_depth_gradient(uint idx, vec3 normal, vec3 receiver_from_light, float distance_to_light, float cone_cos) {
	mat4 projection = spot_lights.data[idx].shadow_matrix;
	vec3 normal_xyw = projection[0].xyw * normal.x + projection[1].xyw * normal.y + projection[2].xyw * normal.z;
	vec3 p = spot_lights.data[idx].position;
	float clip_z_at_light = dot(vec3(projection[0].z, projection[1].z, projection[2].z), p) + projection[3].z + spot_lights.data[idx].shadow_bias;
	float cos_sq = max(cone_cos * cone_cos, 1e-4);
	float inv_focal_sq = 4.0 * (1.0 - cos_sq) / cos_sq;
	float plane_distance = dot(normal, receiver_from_light);
	// At grazing incidence the projected plane becomes singular. The distance
	// floor bounds correction for thin silhouettes and light positions on a plane.
	float min_distance = max(distance_to_light * 0.02, 1e-5);
	float inv_distance = (plane_distance < 0.0 ? -1.0 : 1.0) / max(abs(plane_distance), min_distance);
	return (normal_xyw.xy - 0.5 * normal_xyw.zz) * (clip_z_at_light * inv_focal_sq * inv_distance) / spot_lights.data[idx].atlas_rect.zw;
}

float ange_sample_local_pcf(texture2D shadow_tex, vec2 filter_scale, vec3 coord, vec2 depth_gradient, vec4 rect, float sr, float cr) {
	vec2 texel = scene_data.shadow_atlas_pixel_size;
	vec2 lower = rect.xy + 0.5 * texel;
	vec2 upper = rect.xy + rect.zw - 0.5 * texel;
	// Hardware comparison filters adjacent texel centers with one reference.
	float depth = coord.z + dot(abs(depth_gradient), texel);
	uint samples = sc_soft_shadow_samples();
	if (samples == 0u) {
		vec2 uv = clamp(coord.xy, lower, upper);
		return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(uv, depth + dot(uv - coord.xy, depth_gradient)), 0.0);
	}
	mat2 rot_scaled = mat2(vec2(cr, -sr) * filter_scale, vec2(sr, cr) * filter_scale);
	float sum = 0.0;
	[[dont_unroll]] for (uint i = 0u; i < samples; i++) {
		vec2 uv = clamp(coord.xy + rot_scaled * scene_data.soft_shadow_kernel[i].xy, lower, upper);
		sum += textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(uv, depth + dot(uv - coord.xy, depth_gradient)), 0.0);
	}
	return sum / float(samples);
}

float ange_sample_omni_dp_pcf(texture2D shadow_tex, float blur_scale, vec2 coord, vec4 uv_rect, vec2 flip_offset, float depth, float sr, float cr) {
	uint samples = sc_soft_shadow_samples();
	if (samples == 0u) {
		vec2 pos = uv_rect.xy + (coord * 0.5 + 0.5) * uv_rect.zw;
		return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(pos, depth), 0.0);
	}
	vec2 ofs_scale = blur_scale * 2.0 * scene_data.shadow_atlas_pixel_size / max(uv_rect.zw, vec2(1e-5));
	mat2 rot_scaled = mat2(vec2(cr, -sr) * ofs_scale, vec2(sr, cr) * ofs_scale);
	float sum = 0.0;
	[[dont_unroll]] for (uint i = 0u; i < samples; i++) {
		vec2 sc = coord + rot_scaled * scene_data.soft_shadow_kernel[i].xy;
		float len2 = dot(sc, sc);
		bool flip = len2 > 1.0;
		if (flip) {
			sc *= (2.0 / sqrt(len2) - 1.0);
		}
		sc = uv_rect.xy + (sc * 0.5 + 0.5) * uv_rect.zw;
		if (flip) {
			sc += flip_offset;
		}
		sum += textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(sc, depth), 0.0);
	}
	return sum / float(samples);
}

#include "local_light_sampling_inc.glsl"
#endif

#ifndef TILE_PASS_LOCAL
// 6-Step Micro-Range Screen-Space Contact Shadows (SSCS):
// Seals <4.5cm shadow-map normal-bias Peter-Panning gaps at object bases without casting staircase bands!
float ange_eval_screen_contact_shadow(vec4 prev_clip_pos, vec3 view_geo_n, vec4 clip_dir, float view_dist, float frame_cnt) {
	float dist_fade = 1.0 - smoothstep(12.0, 20.0, view_dist);
	float jitter = ange_shadow_ign(gl_FragCoord.xy + vec2(17.0, 31.0), frame_cnt);
	float normal_bias = max(0.008, view_dist * 0.0025);
	const float t_min = 0.008;
	const float t_max = 0.046;
	const float t_step = (t_max - t_min) * (1.0 / 6.0);
	// Direct view-space -> prev-clip via CPU-premultiplied view_to_prev_clip (eliminates view->world + world->prev_clip).
	vec4 clip_origin = prev_clip_pos + (ange_unified.view_to_prev_clip * vec4(view_geo_n, 0.0)) * normal_bias;
	vec4 pclip = clip_origin + clip_dir * (t_min + jitter * t_step);
	vec4 dclip = clip_dir * t_step;
	float proj32 = prev_projection_matrix[3][2];
	float proj22 = prev_projection_matrix[2][2];
	vec2 prev_depth_scale = ange_unified.prev_depth_scale.xy;
	vec2 depth_scale = prev_depth_scale.x > 0.0 ? prev_depth_scale : vec2(1.0);
	vec2 half_ds = 0.5 * depth_scale;
	vec4 p_uvw = vec4((pclip.xy + vec2(pclip.w)) * half_ds, pclip.z, pclip.w);
	vec4 d_uvw = vec4((dclip.xy + vec2(dclip.w)) * half_ds, dclip.z, dclip.w);
	vec2 uv_lo = 0.003 * depth_scale;
	vec2 uv_hi = 0.997 * depth_scale;
	vec4 p_end = p_uvw + d_uvw * 5.0;
	// At w >= 12, w * 0.0035 >= max_thick. No step can pass both strict tests.
	if (min(p_uvw.w, p_end.w) >= 12.0) {
		return 1.0;
	}

	// By perspective segment convexity, if both endpoints satisfy w > 0.05 and uv in [uv_lo, uv_hi],
	// all six samples lie inside. Wider footprints retain two batches of three fetches.
	float hit_occ = 0.0;
	bool fast_interior = p_uvw.w > 0.05 && p_end.w > 0.05;
	vec2 uv0, uv5;
	if (fast_interior) {
		uv0 = p_uvw.xy / p_uvw.w;
		uv5 = p_end.xy / p_end.w;
		fast_interior = all(greaterThanEqual(uv0, uv_lo)) && all(lessThanEqual(uv0, uv_hi)) &&
				all(greaterThanEqual(uv5, uv_lo)) && all(lessThanEqual(uv5, uv_hi));
	}
	const float max_thick = 0.042;
	if (fast_interior) {
		// UVs already include the history viewport scale. Address full mip 0.
		ivec2 extent = textureSize(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), 0);
		vec2 mip0_size = vec2(extent);
		ivec2 t0 = ivec2(floor(uv0 * mip0_size));
		ivec2 t5 = ivec2(floor(uv5 * mip0_size));
		ivec2 tmin = min(t0, t5);
		ivec2 tmax = max(t0, t5);
		// Repeated additions in the batches may round differently from p_end.
		// Use the original sampler near an outer edge of the cached footprint.
		vec2 slack = min(min(uv0, uv5) * mip0_size - vec2(tmin), vec2(tmax + 1) - max(uv0, uv5) * mip0_size);
		bool interior = all(greaterThan(slack, 2e-6 * mip0_size));
		bool single_texel = interior && all(equal(tmin, tmax)) && all(lessThan(tmin, extent));
		bool gather_quad = interior && all(lessThanEqual(tmax - tmin, ivec2(1)));
		vec4 depths;
		if (single_texel) {
			depths = vec4(texelFetch(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), tmin, 0).r);
		} else if (gather_quad) {
			// At the shared corner, gather returns (01, 11, 10, 00). Clamp
			// covers an unused neighbor at the last row or column.
			vec2 corner = (vec2(tmin) + 1.0) / mip0_size;
			depths = textureGather(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), corner, 0).wzxy;
		}
		[[unroll]] for (int b = 0; b < 2; b++) {
			float f0 = (float(b * 3) + jitter) * (1.0 / 6.0);
			if (b == 1 && hit_occ >= 1.0 - f0 * 0.55) {
				break;
			}
			vec4 pa = p_uvw + d_uvw * float(b * 3);
			vec4 pb = pa + d_uvw;
			vec4 pc = pb + d_uvw;
			vec3 iw = vec3(1.0) / vec3(pa.w, pb.w, pc.w);
			vec3 z3;
			if (single_texel) {
				z3 = vec3(depths.x);
			} else if (gather_quad) {
				ivec2 ta = ivec2(floor(pa.xy * iw.x * mip0_size)) - tmin;
				ivec2 tb = ivec2(floor(pb.xy * iw.y * mip0_size)) - tmin;
				ivec2 tc = ivec2(floor(pc.xy * iw.z * mip0_size)) - tmin;
				ivec3 tap = clamp(ivec3(ta.x, tb.x, tc.x) + 2 * ivec3(ta.y, tb.y, tc.y), 0, 3);
				z3 = vec3(depths[tap.x], depths[tap.y], depths[tap.z]);
			} else {
				z3 = vec3(
						textureLod(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), pa.xy * iw.x, 0.0).r,
						textureLod(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), pb.xy * iw.y, 0.0).r,
						textureLod(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), pc.xy * iw.z, 0.0).r);
			}
			vec3 rz3 = vec3(pa.z, pb.z, pc.z) * iw;
			if (any(greaterThan(z3, max(rz3, vec3(1e-6))))) {
				vec3 w3 = vec3(pa.w, pb.w, pc.w);
				[[unroll]] for (int k = 0; k < 3; k++) {
					float zk = z3[k];
					if (zk > 1e-6 && zk > rz3[k]) {
						float scene_lin_z = proj32 / max(zk + proj22, 1e-6);
						float occ_thickness = w3[k] - scene_lin_z;
						float min_thick = max(0.007, w3[k] * 0.0035);
						if (occ_thickness > min_thick && occ_thickness < max_thick) {
							float fk = f0 + float(k) * (1.0 / 6.0);
							float atten = (1.0 - fk * 0.55) * (1.0 - smoothstep(max_thick * 0.55, max_thick, occ_thickness));
							hit_occ = max(hit_occ, atten);
						}
					}
				}
			}
		}
		return 1.0 - clamp(hit_occ * dist_fade * 0.72, 0.0, 0.72);
	}

	for (int s = 0; s < 6; s++) {
		float frac_t = (float(s) + jitter) * (1.0 / 6.0);
		if (hit_occ >= 1.0 - frac_t * 0.55) {
			break;
		}
		if (p_uvw.w <= 0.05) {
			break;
		}
		float inv_w = 1.0 / p_uvw.w;
		vec2 suv = p_uvw.xy * inv_w;
		if (any(lessThan(suv, uv_lo)) || any(greaterThan(suv, uv_hi))) {
			break;
		}
		float scene_ndc_z = textureLod(sampler2D(prev_depth_pyramid, SAMPLER_NEAREST_CLAMP), suv, 0.0).r;
		if (scene_ndc_z > 1e-6 && scene_ndc_z > p_uvw.z * inv_w) {
			float scene_lin_z = proj32 / max(scene_ndc_z + proj22, 1e-6);
			float occ_thickness = p_uvw.w - scene_lin_z;
			float min_thick = max(0.007, p_uvw.w * 0.0035);
			if (occ_thickness > min_thick && occ_thickness < max_thick) {
				float atten = (1.0 - frac_t * 0.55) * (1.0 - smoothstep(max_thick * 0.55, max_thick, occ_thickness));
				hit_occ = max(hit_occ, atten);
			}
		}
		p_uvw += d_uvw;
	}
	return 1.0 - clamp(hit_occ * dist_fade * 0.72, 0.0, 0.72);
}
#endif

void ange_eval_direct_brdf(
		hvec3 N,
		hvec3 V,
		hvec3 L,
		half size_A,
		hvec3 light_radiance,
		half attenuation,
		half specular_amount,
		uint shading_model,
		hvec3 albedo,
		half roughness,
		half r_clamped,
		half alpha,
		half metallic,
		hvec3 f0,
		half f90,
		half ndotv,
		half fdv_s5,
		inout hvec2 r_kc_ev_clamped,
		inout bool r_have_kc_ev,
		inout hvec3 r_kc_prefactor,
		inout bool r_have_kc_prefactor,
		half param_b,
		half param_g,
		half param_b2,
		inout hvec3 r_diffuse,
		inout hvec3 r_specular) {
	if (attenuation <= half(1e-4)) {
		return;
	}

	half raw_ndotl = min(size_A + dot(N, L), half(1.0));

	// Safe FP16 half-vector + scaled Filament Lagrange identity packed into a single 16-bit half:
	// 4096 * (1 - (N·H)^2) = |64 * (N × (H - N))|^2. H and c0_nh die immediately (minimal Mali VGPR footprint).
	hvec3 h_sum = V + L;
	half h_len2 = dot(h_sum, h_sum);
	bool valid_h = h_len2 > half(1e-4);
	hvec3 H = valid_h ? (h_sum * inversesqrt(h_len2)) : N;
	half ldoth = valid_h ? clamp(size_A + dot(L, H), half(0.0), half(1.0)) : half(0.0);
	half c0_nh = valid_h ? dot(N, H) : half(-1.0);
	half ndoth = clamp(size_A + c0_nh, half(0.0), half(1.0));
	hvec3 nxh64 = cross(N, H - N) * half(64.0);
	half sin2_x4096 = (valid_h && c0_nh + size_A > half(0.0)) ? dot(nxh64, nxh64) : half(4096.0);
	if (size_A > half(0.0) && c0_nh + size_A > half(0.0)) {
		sin2_x4096 = max(sin2_x4096 - half(4096.0) * size_A * (half(2.0) * c0_nh + size_A), half(0.0));
	}

	half cc_atten = half(1.0);

#ifdef TILE_EXTENDED_SHADING
	const bool has_foliage = (tile_view_features & TILE_HAS_FOLIAGE) != 0u;
	const bool has_clearcoat = (tile_view_features & TILE_HAS_CLEARCOAT) != 0u;
	const bool has_character = (tile_view_features & TILE_HAS_CHARACTER) != 0u;

	// 1. Character Rim & Pre-Integrated Soft Wrap Subsurface Scattering:
	if (has_character && shading_model == ANGE_SHADING_CHARACTER) {
		half rim_strength = param_g;
		half sss_or_tint = param_b2;
		if (rim_strength > half(0.001)) {
			half rim_term = pow(max(half(1e-4), half(1.0) - ndotv), max(half(0.5), (half(1.0) - roughness) * half(10.0)));
			r_diffuse += rim_term * rim_strength * mix(hvec3(1.0), albedo, sss_or_tint) * light_radiance * attenuation;
		}
		// Warm skin / character wrap terminator softening:
		half wrap = half(0.28) * max(sss_or_tint, half(0.35));
		half inv_opw = half(1.0) / (half(1.0) + wrap);
		half wrap_nl = clamp((raw_ndotl + wrap) * (inv_opw * inv_opw), half(0.0), half(1.0));
		half core_nl = max(raw_ndotl, half(0.0));
		hvec3 warm_bleed = hvec3(1.0, 0.42, 0.24) * max(wrap_nl - core_nl, half(0.0)) * half(1.35);
		r_diffuse += light_radiance * (hvec3(core_nl) + warm_bleed) * (half(1.0 / M_PI) * attenuation * (half(1.0) - metallic));
	} else {
		half ndotl = max(raw_ndotl, half(0.0));

		// 2. Dual-Lobe ClearCoat (Wet Terrain / Puddles / Rock Glaze / Car Paint):
		if (has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT && param_b > half(0.001)) {
			half clearcoat = param_b;
			half cc_rough = mix(half(0.04), half(0.32), param_g);
			half cc_alpha = cc_rough * cc_rough;
			float Dr = ange_d_ggx_sin2(sin2_x4096, ndoth, cc_alpha);
			half Gr = clamp(half(0.25) / (ldoth * ldoth + half(1e-4)), half(0.0), half(64.0));
			half Fr = mix(half(0.04), half(1.0), ange_schlick5_h(ldoth)) * clearcoat;
			cc_atten = half(1.0) - Fr;
			half cc_term = half(min(Dr * float(Gr) * float(Fr * ndotl * attenuation * specular_amount), 65000.0));
			r_specular += light_radiance * cc_term;
		}

		// 3. Disney Burley Diffuse + Two-Sided Foliage Backlit Translucency:
		if (metallic < half(0.999)) {
			half fd90_m1 = half(2.0) * ldoth * ldoth * roughness - half(0.5);
			half fdv = half(1.0) + fd90_m1 * fdv_s5;
			half fdl = half(1.0) + fd90_m1 * ange_schlick5_h(ndotl);
			half diff_brdf_nl = half(1.0 / M_PI) * fdv * fdl * ndotl;
			r_diffuse += light_radiance * (diff_brdf_nl * attenuation * cc_atten);

			if (has_foliage && shading_model == ANGE_SHADING_TWO_SIDED_FOLIAGE && param_b > half(0.001)) {
				// Forward-scattered Mie phase boost when looking toward the sun through leaves/grass:
				half back_nl = clamp(dot(-N, L), half(0.0), half(1.0));
				half vml = clamp(dot(V, -L), half(0.0), half(1.0));
				half view_sun_phase = half(0.45) + half(1.35) * (vml * vml * vml);
				hvec3 a_cl = max(albedo, hvec3(0.02));
				hvec3 leaf_tint = sqrt(a_cl * sqrt(a_cl)) * param_b;
				r_diffuse += light_radiance * leaf_tint * ((half(0.25) + half(0.75) * back_nl) * view_sun_phase * half(1.0 / M_PI) * attenuation);
			}
		}
	}
#else
	{
		half ndotl = max(raw_ndotl, half(0.0));
		if (metallic < half(0.999)) {
			half fd90_m1 = half(2.0) * ldoth * ldoth * roughness - half(0.5);
			half fdv = half(1.0) + fd90_m1 * fdv_s5;
			half fdl = half(1.0) + fd90_m1 * ange_schlick5_h(ndotl);
			half diff_brdf_nl = half(1.0 / M_PI) * fdv * fdl * ndotl;
			r_diffuse += light_radiance * (diff_brdf_nl * attenuation);
		}
	}
#endif

	// 4. Shared Single-Scatter + Kulla-Conty Multi-Scatter GGX Specular (all shading models):
	half ndotl_spec = max(raw_ndotl, half(0.0));
	if (ndotl_spec > half(0.0) && specular_amount > half(0.001)) {
		// Fetch Kulla-Conty LUT before evaluating D/G/F so spec_single & F are never live across texture stalls.
		if (!r_have_kc_prefactor) {
			if (!r_have_kc_ev) {
				r_kc_ev_clamped = hvec2(textureLod(sampler2D(kulla_conty_lut, SAMPLER_LINEAR_CLAMP), vec2(clamp(float(ndotv), 0.01, 0.99), clamp(float(r_clamped), 0.01, 0.99)), 0.0).rg);
				r_have_kc_ev = true;
			}
			half e_avg_px = max(r_kc_ev_clamped.g, half(0.02));
			hvec3 f_avg_px = f0 + (hvec3(1.0) - f0) * half(1.0 / 21.0);
			r_kc_prefactor = ((f_avg_px * f_avg_px * e_avg_px) / max(hvec3(1.0) - f_avg_px * (half(1.0) - e_avg_px), hvec3(1e-4))) *
					((half(1.0) - r_kc_ev_clamped.r) / max(half(3.14159265) * (half(1.0) - e_avg_px), half(1e-4)));
			r_have_kc_prefactor = true;
		}
		hvec3 spec_multi = hvec3(0.0);
		if (max(r_kc_prefactor.r, max(r_kc_prefactor.g, r_kc_prefactor.b)) > half(1e-4)) {
			half e_l = half(textureLod(sampler2D(kulla_conty_lut, SAMPLER_LINEAR_CLAMP), vec2(clamp(float(ndotl_spec), 0.01, 0.99), clamp(float(r_clamped), 0.01, 0.99)), 0.0).r);
			spec_multi = r_kc_prefactor * (half(1.0) - e_l);
		}
		float D = ange_d_ggx_sin2(sin2_x4096, ndoth, alpha);
		half G = ange_v_ggx_hammon_h(ndotl_spec, ndotv, alpha);
		hvec3 F = f0 + (f90 - f0) * ange_schlick5_h(ldoth);
		half spec_scale = ndotl_spec * attenuation * cc_atten * specular_amount;
		half dg_scaled = half(min(D * float(G) * float(spec_scale), 65000.0));
		r_specular += (dg_scaled * F + spec_multi * spec_scale) * light_radiance;
	}
}
#endif // !TILE_PASS_SHARP_REFL && !TILE_PASS_INDIRECT
#endif // !TILE_PASS_ANY_FOG

#if !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_DIR)
#ifdef USE_RADIANCE_OCTMAP_ARRAY
// Compute the octahedral coordinates once for both roughness layers. During
// capture transitions each sky needs its own orientation and fallback color.
void ange_sky_layers(vec3 direction, float layer, bool fetch_next, out vec3 low, out vec3 high) {
	float next_layer = min(layer + 1.0, MAX_ROUGHNESS_LOD);
	if ((tile_view_features & TILE_SKY_CAPTURE_BLEND) != 0u) {
		low = sample_sky_radiance(direction, layer, 0.0).rgb;
		high = fetch_next ? sample_sky_radiance(direction, next_layer, 0.0).rgb : low;
	} else {
		vec2 border = vec2(scene_data.radiance_border_size, 1.0 - 2.0 * scene_data.radiance_border_size);
		vec2 uv = vec3_to_oct_with_border(direction, border);
		low = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(uv, layer), 0.0).rgb;
		high = fetch_next ? textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(uv, next_layer), 0.0).rgb : low;
	}
}
#endif

#ifndef TILE_PASS_INDIRECT
vec4 ange_legacy_fog_process(vec3 vertex) {
#ifdef TILE_PASS_SHARP_REFL
	const vec3 fog_color = vec3(0.0);
#else
	vec3 fog_color = scene_data.fog_light_color;
	if (sc_use_fog_aerial_perspective()) {
		vec3 cube_view = scene_data.radiance_inverse_xform * vertex;
		float mip_level = mix(1.0 / MAX_ROUGHNESS_LOD, 1.0, 1.0 - (abs(vertex.z) - scene_data.z_near) / max(scene_data.z_far - scene_data.z_near, 1e-3));
#ifdef USE_RADIANCE_OCTMAP_ARRAY
		float roughness_lod;
		float blend = modf(mip_level * MAX_ROUGHNESS_LOD, roughness_lod);
		vec3 sky_a, sky_b;
		ange_sky_layers(cube_view, roughness_lod, true, sky_a, sky_b);
		fog_color = mix(fog_color, mix(sky_a, sky_b, blend), scene_data.fog_aerial_perspective);
#else
		fog_color = mix(fog_color, sample_sky_radiance(cube_view, 0.0, mip_level * MAX_ROUGHNESS_LOD).rgb, scene_data.fog_aerial_perspective);
#endif
	}
	if (sc_use_fog_sun_scatter()) {
		vec3 vdir = normalize(vertex);
		uint dcount = sc_directional_lights(scene_data.directional_light_count);
		for (uint i = 0u; i < dcount; i++) {
			vec3 lcol = directional_lights.data[i].color * directional_lights.data[i].energy;
			float sd = max(dot(vdir, directional_lights.data[i].direction), 0.0);
			float sd2 = sd * sd;
			float sd4 = sd2 * sd2;
			fog_color += lcol * (sd4 * sd4) * scene_data.fog_sun_scatter;
		}
	}
#endif
	float fog_amount = 0.0;
	float vlen = length(vertex);
	if (sc_use_depth_fog()) {
		float fz = smoothstep(scene_data.fog_depth_begin, scene_data.fog_depth_end, vlen);
		fog_amount = pow(fz, scene_data.fog_depth_curve) * scene_data.fog_density;
	} else {
		fog_amount = 1.0 - exp(min(0.0, -vlen * scene_data.fog_density));
	}
	if (sc_use_fog_height_density()) {
		float y = dot(scene_data.inv_view_matrix[1].xyz, vertex) + scene_data.inv_view_matrix[1].w;
		float vfog = 1.0 - exp(min(0.0, (y - scene_data.fog_height) * scene_data.fog_height_density));
		fog_amount = max(vfog, fog_amount);
	}
	return vec4(fog_color, clamp(fog_amount, 0.0, 1.0));
}
#endif // !TILE_PASS_INDIRECT
#endif // !TILE_PASS_LOCAL && !TILE_PASS_DIR

#if defined(TILE_PASS_CAMERA_WATER) || (!defined(TILE_PASS_ANY_FOG) && !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_DIR) && !defined(TILE_PASS_INDIRECT) && !defined(TILE_PASS_SHARP_REFL) && !defined(TILE_PASS_BASE))
#include "camera_water_inc.glsl"
#endif
#if !defined(TILE_PASS_ANY_FOG) && !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_INDIRECT) && !defined(TILE_PASS_SHARP_REFL)
#include "water_receiver_inc.glsl"
#endif

vec3 ange_tile_vertex(float raw_depth) {
	vec2 ndc_xy = gl_FragCoord.xy * (2.0 * scene_data.screen_pixel_size) - 1.0;
#ifdef USE_MULTIVIEW
	// The eye transform can rotate the first two inverse projection columns.
	vec4 p_view_h = inv_projection_matrix * vec4(ndc_xy, raw_depth, 1.0);
#else
	// Single-view jitter and asymmetric frusta leave these columns diagonal.
	vec4 p_view_h = inv_projection_matrix[2] * raw_depth + inv_projection_matrix[3];
	p_view_h.xy += vec2(inv_projection_matrix[0].x, inv_projection_matrix[1].y) * ndc_xy;
#endif
	return p_view_h.xyz / max(p_view_h.w, 1e-6);
}

#ifdef TILE_PASS_FOG
void main() {
	vec4 g2 = subpassLoad(gbuf2_in);
	uint flags = uint(floor(g2.a * 255.0 + 0.5));
	if ((flags & (ANGE_GBUF_FLAG_VALID | ANGE_GBUF_FLAG_FOG_DISABLED)) != ANGE_GBUF_FLAG_VALID) {
		frag_lighting = vec4(0.0);
		frag_transmittance = vec4(1.0);
		return;
	}
	float raw_depth = subpassLoad(gbuf_depth_in).r;
	if (raw_depth <= 1e-7) {
		frag_lighting = vec4(0.0);
		frag_transmittance = vec4(1.0);
		return;
	}
	vec3 vertex = ange_tile_vertex(raw_depth);
#ifdef USE_MULTIVIEW
	vec3 view_origin = scene_data.eye_offset[ViewIndex].xyz;
#else
	vec3 view_origin = vec3(0.0);
#endif
	vec3 view_seg = vertex - view_origin;
	float view_ray_len2 = dot(view_seg, view_seg);
	float view_ray_inv = inversesqrt(max(view_ray_len2, 1e-20));
	float view_ray_len = view_ray_len2 * view_ray_inv;
	vec3 view_ray_dir = view_seg * view_ray_inv;
	float inv_lum = view_pre_exposure(ViewIndex) / float(sc_luminance_multiplier());
#ifdef TILE_NATIVE_FOG
	AirSegment native_hfog = air_identity();
	bool use_native_hfog = false;
	vec4 legacy_fog = vec4(0.0);
#ifdef TILE_NATIVE_FOG
	if (scene_data.air.froxel_params.x > 0.0 && scene_data.height_fog.control.w > 0.0) {
		use_native_hfog = true;
		native_hfog = scene_data.height_fog_view.x > 0.0
				? native_near_fog(vertex)
				: native_near_fog_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_origin, view_ray_dir, view_ray_len, -vertex.z);
		if (scene_data.height_fog.options.z == 0.0 && !sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
			legacy_fog = ange_legacy_fog_process(vertex);
			native_hfog = air_compose(native_hfog, air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a)));
		}
	} else
#endif
			if ((tile_view_features & TILE_NATIVE_HEIGHT_FOG) != 0u && scene_data.height_fog.options.z > 0.0) {
		use_native_hfog = true;
		native_hfog = air_from_fog(scene_data.height_fog_view.x > 0.0
						? native_height_fog_process(vertex)
						: native_height_fog_process_ray(view_origin, view_ray_dir, view_ray_len));
	} else if (!sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
		legacy_fog = ange_legacy_fog_process(vertex);
	}
	if ((tile_view_features & TILE_AERIAL_PERSPECTIVE) != 0u && native_ap_enabled()) {
		AirSegment ap = scene_data.height_fog_view.x > 0.0
				? native_ap_process(vertex)
				: native_ap_process_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_ray_len);
		if (!use_native_hfog) {
			native_hfog = air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a));
		}
		native_hfog = air_compose(native_hfog, ap);
		if (scene_data.aerial_perspective.z > 0.0) {
			native_hfog = ap;
		}
		use_native_hfog = true;
	}
	if (use_native_hfog) {
		float air_debug = scene_data.aerial_perspective.z > 0.0 ? scene_data.aerial_perspective.z : scene_data.height_fog.options.y;
		if (air_debug == 1.0) {
			frag_lighting = vec4(clamp(vec3(native_hfog.transmittance) * inv_lum, vec3(0.0), vec3(65000.0)), 0.0);
			frag_transmittance = vec4(0.0);
		} else if (air_debug == 2.0) {
			frag_lighting = vec4(clamp(scene_rec709_to_working(native_hfog.inscatter, scene_data.flags) * inv_lum, vec3(0.0), vec3(65000.0)), 0.0);
			frag_transmittance = vec4(0.0);
		} else {
			vec3 fog_L = scene_rec709_to_working(native_hfog.inscatter, scene_data.flags) * scene_data.emissive_exposure_normalization * inv_lum;
			frag_lighting = vec4(clamp(fog_L, vec3(0.0), vec3(65000.0)), 0.0);
			frag_transmittance = vec4(clamp(native_hfog.transmittance, vec3(0.0), vec3(1.0)), 1.0);
		}
		return;
	} else if (legacy_fog.a > 0.0) {
		frag_lighting = vec4(clamp(scene_rec709_to_working(legacy_fog.rgb, scene_data.flags) * legacy_fog.a * inv_lum, vec3(0.0), vec3(65000.0)), 0.0);
		frag_transmittance = vec4(vec3(1.0 - legacy_fog.a), 1.0);
		return;
	}
#else
	if (!sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
		vec4 legacy_fog = ange_legacy_fog_process(vertex);
		if (legacy_fog.a > 0.0) {
			frag_lighting = vec4(clamp(scene_rec709_to_working(legacy_fog.rgb, scene_data.flags) * legacy_fog.a * inv_lum, vec3(0.0), vec3(65000.0)), 0.0);
			frag_transmittance = vec4(vec3(1.0 - legacy_fog.a), 1.0);
			return;
		}
	}
#endif
	frag_lighting = vec4(0.0);
	frag_transmittance = vec4(1.0);
}
#elif defined(TILE_PASS_FOG_COMPOSE)
void main() {
	vec4 prev_lit = subpassLoad(scene_color_in);
	vec4 g2 = subpassLoad(gbuf2_in);
	uint flags = uint(floor(g2.a * 255.0 + 0.5));
	float raw_depth = subpassLoad(gbuf_depth_in).r;
	bool valid_px = (flags & ANGE_GBUF_FLAG_VALID) != 0u && raw_depth > 1e-7;
	vec3 out_rgb = prev_lit.rgb;
	float inv_lum = view_pre_exposure(ViewIndex) / float(sc_luminance_multiplier());
#ifdef TILE_PASS_CAMERA_WATER
	vec2 wl_bounds = vec2(0.0);
	bool full_underwater = (tile_view_features & TILE_CAMERA_WATER_SUBMERGED) != 0u;
	if (!full_underwater && (tile_view_features & TILE_CAMERA_WATER) != 0u && ange_unified.water_extinction.w != 0.0) {
		wl_bounds = camera_water_bounds();
		full_underwater = water_view_fully_submerged_bounds(wl_bounds);
	}
	float water_d = 0.0;
	bool apply_water_lens = false;
#else
	const bool full_underwater = false;
#endif
	if (valid_px) {
		vec3 vertex = ange_tile_vertex(raw_depth);
#ifdef USE_MULTIVIEW
		vec3 view_origin = scene_data.eye_offset[ViewIndex].xyz;
#else
		vec3 view_origin = vec3(0.0);
#endif
		vec3 view_seg = vertex - view_origin;
		float view_ray_len2 = dot(view_seg, view_seg);
		float view_ray_inv = inversesqrt(max(view_ray_len2, 1e-20));
		float view_ray_len = view_ray_len2 * view_ray_inv;
		vec3 view_ray_dir = view_seg * view_ray_inv;
		if ((flags & ANGE_GBUF_FLAG_FOG_DISABLED) == 0u && !full_underwater) {
			AirSegment native_hfog = air_identity();
			bool use_native_hfog = false;
			vec4 legacy_fog = vec4(0.0);
			if (scene_data.air.froxel_params.x > 0.0 && scene_data.height_fog.control.w > 0.0) {
				use_native_hfog = true;
				native_hfog = scene_data.height_fog_view.x > 0.0
						? native_near_fog(vertex)
						: native_near_fog_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_origin, view_ray_dir, view_ray_len, -vertex.z);
				if (scene_data.height_fog.options.z == 0.0 && !sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
					legacy_fog = ange_legacy_fog_process(vertex);
					native_hfog = air_compose(native_hfog, air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a)));
				}
			} else if ((tile_view_features & TILE_NATIVE_HEIGHT_FOG) != 0u && scene_data.height_fog.options.z > 0.0) {
				use_native_hfog = true;
				native_hfog = air_from_fog(scene_data.height_fog_view.x > 0.0
								? native_height_fog_process(vertex)
								: native_height_fog_process_ray(view_origin, view_ray_dir, view_ray_len));
			} else if (!sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
				legacy_fog = ange_legacy_fog_process(vertex);
			}
			if ((tile_view_features & TILE_AERIAL_PERSPECTIVE) != 0u && native_ap_enabled()) {
				AirSegment ap = scene_data.height_fog_view.x > 0.0
						? native_ap_process(vertex)
						: native_ap_process_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_ray_len);
				if (!use_native_hfog) {
					native_hfog = air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a));
				}
				native_hfog = air_compose(native_hfog, ap);
				if (scene_data.aerial_perspective.z > 0.0) {
					native_hfog = ap;
				}
				use_native_hfog = true;
			}
			if (use_native_hfog) {
				float air_debug = (tile_view_features & TILE_FOG_DEBUG) == 0u ? 0.0 : (scene_data.aerial_perspective.z > 0.0 ? scene_data.aerial_perspective.z : scene_data.height_fog.options.y);
				if (air_debug == 1.0) {
					out_rgb = vec3(native_hfog.transmittance) * inv_lum;
				} else if (air_debug == 2.0) {
					out_rgb = scene_rec709_to_working(native_hfog.inscatter, scene_data.flags) * inv_lum;
				} else {
					vec3 fog_L = scene_rec709_to_working(native_hfog.inscatter, scene_data.flags) * scene_data.emissive_exposure_normalization * inv_lum;
					out_rgb = prev_lit.rgb * clamp(native_hfog.transmittance, vec3(0.0), vec3(1.0)) + fog_L;
				}
			} else if (legacy_fog.a > 0.0) {
				vec3 fog_L = scene_rec709_to_working(legacy_fog.rgb, scene_data.flags) * legacy_fog.a * inv_lum;
				out_rgb = prev_lit.rgb * (1.0 - legacy_fog.a) + fog_L;
			}
		}
#ifdef TILE_PASS_CAMERA_WATER
		if ((tile_view_features & TILE_CAMERA_WATER) != 0u) {
			if (ange_unified.water_extinction.w != 0.0) {
				CameraWaterTransport w = camera_water_transport_ray_submerged(vertex, view_ray_dir, view_ray_len, (flags & ANGE_GBUF_FLAG_FOG_DISABLED) == 0u, full_underwater);
				if ((tile_view_features & TILE_WORKING_ACESCG) != 0u) {
					w.inscatter = max(SCENE_REC709_TO_AP1 * w.inscatter, vec3(0.0));
				}
				vec3 wet_rgb = prev_lit.rgb * w.transmittance + w.inscatter * inv_lum;
				if (full_underwater) {
					out_rgb = wet_rgb;
				} else if (w.coverage > 0.0) {
					out_rgb = mix(out_rgb, wet_rgb, w.coverage);
				}
				water_d = w.water_d;
				apply_water_lens = !full_underwater || ange_unified.water_reflection_params.w > 0.0;
			} else {
				apply_water_lens = true;
			}
		}
#endif
	}
#ifdef TILE_PASS_CAMERA_WATER
	if ((tile_view_features & TILE_CAMERA_WATER) != 0u) {
		if (ange_unified.water_extinction.w != 0.0) {
			if (apply_water_lens) {
				out_rgb = camera_water_lens_with_d_bounds(out_rgb, water_d, wl_bounds);
			}
		} else if (valid_px) {
			out_rgb = camera_water_lens(out_rgb);
		}
	}
#endif
	frag_lighting = vec4(clamp(out_rgb, vec3(0.0), vec3(65000.0)), prev_lit.a);
}
#else
void main() {
#ifdef TILE_LOCAL_MRT
	unused_normal = vec4(0.0);
#endif
#ifdef TILE_PASS_LOCAL
	// The CPU only issues this draw for nonempty grids. A 16x16 tile covers
	// whole derivative quads, so empty tiles can skip even the depth load.
	// These lanes contribute neither a slot range nor bits to the subgroup below.
	uint zbin_count = ange_unified.capsule_and_zbin_counts.w;
	uint tile_base = ange_tile_base();
	bool single_word = zbin_count <= 32u;
	uint tile_mask0 = single_word ? zbin_grid.data[tile_base] : 1u;
	if (single_word && tile_mask0 == 0u) {
		frag_lighting = empty_lighting;
		return;
	}
#endif
#ifndef TILE_PASS_SHARP_REFL
	float raw_depth = subpassLoad(gbuf_depth_in).r;
	vec3 vertex = ange_tile_vertex(raw_depth);
#ifndef TILE_PASS_INDIRECT
	// Compute derivatives before any per-pixel exits. The split pipeline keys
	// retain directional/contact shadows in base and spot/area shadows and projectors in local.
	const bool need_geo_normal = (tile_view_features & (TILE_DIRECTIONAL_SHADOWS | TILE_CONTACT_SHADOWS | TILE_SPOT_SHADOWS)) != 0u || sc_tile_area_shadows();
	vec3 dv_dx = vec3(0.0);
	vec3 dv_dy = vec3(0.0);
	vec3 geo_raw_early = vec3(0.0);
	float max_deriv2_early = 0.0;
	if (need_geo_normal || sc_use_light_projector()) {
		dv_dx = dFdx(vertex);
		dv_dy = dFdy(vertex);
		geo_raw_early = cross(dv_dx, dv_dy);
		max_deriv2_early = max(dot(dv_dx, dv_dx), dot(dv_dy, dv_dy));
	}
#endif
	float view_dist = max(-vertex.z, 1e-6);
#ifdef TILE_PASS_LOCAL
	if (view_dist > ange_unified.zbin_depth_params.w) {
		frag_lighting = empty_lighting;
		return;
	}
#endif
	if (raw_depth <= 1e-7) {
#ifdef EXPORT_NORMAL_ROUGHNESS
		compact_normal = vec4(0.0);
#endif
		frag_lighting = empty_lighting;
		return;
	}
#endif

	hvec4 g2 = hvec4(subpassLoad(gbuf2_in));
	uint flags = uint(g2.a * half(255.0) + half(0.5));
#ifdef TILE_PASS_SHARP_REFL
	if ((flags & (ANGE_GBUF_FLAG_VALID | ANGE_GBUF_FLAG_AMBIENT_DISABLED)) != ANGE_GBUF_FLAG_VALID) {
		frag_lighting = empty_lighting;
		return;
	}
#elif !defined(EXPORT_NORMAL_ROUGHNESS)
	if ((flags & ANGE_GBUF_FLAG_VALID) == 0u) {
		frag_lighting = empty_lighting;
		return;
	}
#endif

	hvec4 g0 = hvec4(subpassLoad(gbuf0_in));
	half roughness = clamp(g0.a, half(0.0), half(1.0));
#ifdef TILE_PASS_SHARP_REFL
	// The upper end of the reflection fade never exceeds 0.85.
	if (float(roughness) >= 0.85) {
		frag_lighting = empty_lighting;
		return;
	}
#endif
	hvec4 g1 = hvec4(subpassLoad(gbuf1_in));
#ifndef TILE_PASS_SHARP_REFL
	hvec3 N = ange_oct_unpack_normal_h(g1.rg);
#endif
#ifdef EXPORT_NORMAL_ROUGHNESS
	if ((flags & ANGE_GBUF_FLAG_VALID) == 0u) {
		compact_normal = ange_compact_normal(ange_inv_view_dir_h(N), roughness, flags);
		frag_lighting = empty_lighting;
		return;
	}
#endif

	const bool working_acescg = (tile_view_features & TILE_WORKING_ACESCG) != 0u;
	hvec3 albedo = working_acescg ? max(hmat3(SCENE_REC709_TO_AP1) * g0.rgb, hvec3(0.0)) : g0.rgb;
#ifdef TILE_EXTENDED_SHADING
	const bool has_foliage = (tile_view_features & TILE_HAS_FOLIAGE) != 0u;
#ifdef TILE_PASS_SHARP_REFL
	const bool has_clearcoat = false;
#else
	const bool has_clearcoat = (tile_view_features & TILE_HAS_CLEARCOAT) != 0u;
#endif
	const bool has_character = (tile_view_features & TILE_HAS_CHARACTER) != 0u;
	const bool has_any_extended = has_foliage || has_clearcoat || has_character;
	uint shading_model = has_any_extended ? uint(g1.a * half(3.0) + half(0.5)) : ANGE_SHADING_STANDARD_PBR;

	half mat_ao = g2.r;
	half metallic = half(0.0);
	half specular = half(0.5);
	half ao_light_affect = half(0.0);

	if (shading_model == ANGE_SHADING_STANDARD_PBR) {
		metallic = g1.b;
		specular = g2.g;
		ao_light_affect = g2.b;
	} else if (has_foliage && shading_model == ANGE_SHADING_TWO_SIDED_FOLIAGE) {
		metallic = half(0.0);
		ao_light_affect = g2.g;
		specular = g2.b;
	} else if (has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT) {
		uint coat = uint(round(float(g1.b) * 1023.0));
		uint base = uint(round(float(g2.b) * 255.0));
		metallic = g2.g;
		float s = float(base & 15u);
		specular = half(s <= 8.0 ? s / 16.0 : 0.5 + (s - 8.0) / 14.0);
		ao_light_affect = half(float(base >> 4u) / 15.0);
		g1.b = half(float(coat & 31u) / 31.0);
		g2.g = half(float(coat >> 5u) / 31.0);
	} else if (has_character) {
		metallic = g1.b;
		specular = half(0.5);
	} else {
		metallic = g1.b;
		specular = g2.g;
		ao_light_affect = g2.b;
	}
#else
	const bool has_foliage = false;
	const bool has_clearcoat = false;
	const bool has_character = false;
	uint shading_model = ANGE_SHADING_STANDARD_PBR;
	half mat_ao = g2.r;
	half metallic = g1.b;
	half specular = g2.g;
	half ao_light_affect = g2.b;
#endif

	half dielectric_f0 = half(0.16) * specular * specular;
	hvec3 f0 = mix(hvec3(dielectric_f0), albedo, hvec3(metallic));
#ifdef TILE_EXTENDED_SHADING
	if (has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT && g1.b > half(0.001)) {
		hvec3 f0_cc = clamp(f0 * (f0 * (half(0.941892) - half(0.263008) * f0) + half(0.346479)) - half(0.0285998), hvec3(0.0), hvec3(1.0));
		f0 = mix(f0, f0_cc, g1.b);
	}
#endif

#ifndef TILE_PASS_LOCAL
	bool has_base_spec = (specular > half(0.0) || metallic > half(0.0));
#ifdef TILE_PASS_SHARP_REFL
	float raw_depth = subpassLoad(gbuf_depth_in).r;
	if (raw_depth <= 1e-7) {
		frag_lighting = empty_lighting;
		return;
	}
	vec3 vertex = ange_tile_vertex(raw_depth);
	hvec3 N = ange_oct_unpack_normal_h(g1.rg);
	const bool eval_base_spec = true;
#endif

	vec3 world_pos = vec3(0.0);
	bool have_world_pos = false;
	vec4 prev_clip_pos = vec4(0.0);
	bool have_prev_clip = false;
#endif

#ifdef USE_MULTIVIEW
	vec3 view_origin = scene_data.eye_offset[ViewIndex].xyz;
#else
	vec3 view_origin = vec3(0.0);
#endif
	vec3 view_seg = vertex - view_origin;
	hvec3 V = current_projection_matrix[3][3] > 0.5 ? hvec3(0.0, 0.0, 1.0) : hvec3(-view_seg * inversesqrt(max(dot(view_seg, view_seg), 1e-20)));
	half ndotv_raw = dot(N, V);
	half ndotv_px = clamp(ndotv_raw, half(0.0), half(1.0));
#ifndef TILE_PASS_LOCAL
	float base_f0 = float(max(f0.r, max(f0.g, f0.b)));
	float view_reflectance = mix(base_f0, 1.0, float(ange_schlick5_h(ndotv_px)));
	bool defer_base_spec = false;
#if defined(TILE_WORLD_REFLECTIONS_ENABLED) && (defined(TILE_DEFER_SHARP_WORLD_REFL) || defined(TILE_PASS_SHARP_REFL))
	// Partition the entire base lobe, including probe coverage and the sky remainder.
	if ((tile_view_features & TILE_WORLD_REFLECTIONS) != 0u && ange_unified.gi_cascade_scroll_offset[0].y >= 0.5 && has_base_spec) {
		defer_base_spec = ange_needs_sharp_world_reflection(float(roughness), view_reflectance);
	}
#endif
#ifdef TILE_PASS_SHARP_REFL
	if (!defer_base_spec) {
		frag_lighting = empty_lighting;
		return;
	}
#else
	bool eval_base_spec = has_base_spec && !defer_base_spec;
#endif
#endif
	hvec2 kc_ev_clamped = hvec2(1.0);
	bool have_kc_ev = false;

#if !defined(TILE_PASS_SHARP_REFL) && !defined(TILE_PASS_INDIRECT)
	float shadow_view_dist = max(view_dist, 0.05);

	// Reconstruct unperturbed geometric triangle normal from R32_SFLOAT view-space position derivatives
	// (falling back to N at silhouettes) for shadow normal-bias parity with Forward rendering.
	// Skip cross/inversesqrt when shadows & contact shadows cannot execute on this pixel.
	vec3 N_f = vec3(N);
	vec3 geo_N = N_f;
	if (need_geo_normal && (flags & ANGE_GBUF_FLAG_SHADOWS_DISABLED) == 0u) {
		float geo_len2 = dot(geo_raw_early, geo_raw_early);
		if (geo_len2 > 1e-12 && max_deriv2_early < 0.025 * shadow_view_dist * shadow_view_dist) {
			geo_N = geo_raw_early * inversesqrt(geo_len2);
			if (dot(geo_N, N_f) < 0.0) {
				geo_N = -geo_N;
			}
		}
	}

	hvec3 diffuse_light = hvec3(0.0);
	hvec3 direct_specular_light = hvec3(0.0);
	// Pre-scale high-dynamic-range physical lights (e.g. 100,000 Lux sun or high-lumen
	// area/spot lamps) into FP16-safe radiance BEFORE clamping/accumulating in hvec3.
	// When view_pre_exposure >= 1.0 (legacy non-physical scenes), direct_prescale == 1.0
	// so every arithmetic op stays bit-identical to the legacy path.
	float view_pre_exp_f = view_pre_exposure(ViewIndex);
	float direct_prescale = min(max(view_pre_exp_f, 1e-12), 1.0);
	float inv_direct_prescale = 1.0 / direct_prescale;

	// Hoist light-independent view BRDF terms once per pixel; compute Kulla-Conty lazily on first lit specular.
	half ndotv_brdf = max(ndotv_raw, half(1e-4));
	half fdv_s5_px = ange_schlick5_h(ndotv_brdf);
	half r_clamped_px = max(roughness, half(0.045));
	half alpha_px = r_clamped_px * r_clamped_px;
	half f90_px = clamp(dot(f0, hvec3(50.0 * 0.33)), metallic, half(1.0));
	hvec3 kc_prefactor_px = hvec3(0.0);
	bool have_kc_prefactor = false;

	const bool check_receiver_mask = (tile_view_features & TILE_CHECK_RECEIVER_MASK) != 0u;
	uint receiver_mask = check_receiver_mask ? tile_lighting.receiver_masks[flags >> 6u] : 0u;
	bool one_sided = !(has_foliage || has_character) || shading_model == ANGE_SHADING_STANDARD_PBR || shading_model == ANGE_SHADING_CLEARCOAT;

#if !defined(TILE_PASS_LOCAL) && !defined(TILE_PASS_INDIRECT)
	// 1. Directional Lights + D32_SFLOAT 2048^2 PCSS Variable-Penumbra Shadows + Screen-Space Contact Shadows:
	uint dir_count = sc_directional_lights(scene_data.directional_light_count);
#ifdef TILE_SINGLE_DIRECTIONAL_EXIT
	// A zero dynamic bound makes this true only for SHADER_COUNT_SINGLE.
	// Give that specialization a constant exit at every loop back-edge so the
	// shadow and BRDF code can use a literal light index even with dont_unroll.
	bool single_directional = sc_directional_lights(0u) == 1u;
#endif
	[[dont_unroll]] for (uint i = 0u; i < dir_count; i++) {
		if ((check_receiver_mask && (directional_lights.data[i].mask & receiver_mask) == 0u) || directional_lights.data[i].energy == 0.0) {
#ifdef TILE_SINGLE_DIRECTIONAL_EXIT
			if (single_directional) {
				break;
			}
#endif
			continue;
		}
		// DirectionalLightData.direction is pre-normalized in LightStorage::update_light_buffers.
		vec3 L = directional_lights.data[i].direction;
		half L_size_A = (tile_view_features & TILE_DIRECTIONAL_LIGHT_SIZE) != 0u ? clamp(half(directional_lights.data[i].size), half(0.0), half(1.0)) : half(0.0);
		hvec3 L_h = hvec3(L);
		// These two BRDFs have zero response outside the finite light's hemisphere.
		// Characters and two-sided materials also receive wrapped or transmitted light.
		if (one_sided && dot(N, L_h) + L_size_A <= half(0.0)) {
#ifdef TILE_SINGLE_DIRECTIONAL_EXIT
			if (single_directional) {
				break;
			}
#endif
			continue;
		}
		float shadow = 1.0;
		if ((tile_view_features & TILE_DIRECTIONAL_SHADOWS) != 0u && (flags & ANGE_GBUF_FLAG_SHADOWS_DISABLED) == 0u && directional_lights.data[i].shadow_opacity > 0.001) {
			float s_pssm = ange_eval_directional_pssm_shadow(i, vertex, geo_N, scene_data.taa_frame_count);
			if ((tile_view_features & TILE_CONTACT_SHADOWS) != 0u && shadow_view_dist < ange_unified.zbin_depth_params.z && s_pssm > 0.02 && (!has_foliage || shading_model != ANGE_SHADING_TWO_SIDED_FOLIAGE) && dot(geo_N, L) > 0.02) {
				if (!have_prev_clip) {
					prev_clip_pos = ange_unified.view_to_prev_clip * vec4(vertex, 1.0);
					have_prev_clip = true;
				}
				vec4 cs_clip_dir = (i == 0u) ? ange_unified.primary_sun_prev_clip_dir : (ange_unified.view_to_prev_clip * vec4(L, 0.0));
				s_pssm *= ange_eval_screen_contact_shadow(prev_clip_pos, geo_N, cs_clip_dir, shadow_view_dist, scene_data.taa_frame_count);
			}
			shadow = mix(1.0, s_pssm, directional_lights.data[i].shadow_opacity);
		}

		if (shadow > 1e-5) {
			vec3 sun = directional_lights.data[i].color * directional_lights.data[i].energy;
			if (i == 0u && scene_data.air.cloud_shadow_params.x > 0.5) {
				sun *= sample_unified_cloud_transmittance(ange_inv_view_point(vertex), ange_inv_view_dir(L));
			}
			if ((tile_view_features & TILE_WATER_RECEIVER) != 0u && i == 0u && ange_unified.water_caustic_params.x > 0.0) {
				world_pos = ange_inv_view_point(vertex);
				have_world_pos = true;
				float wy = water_receiver_surface_y_above(world_pos);
				if (wy > -1e4 && wy - world_pos.y > 0.08) {
					sun *= water_receiver_sun(world_pos, wy, ange_inv_view_dir(L));
				}
			}
			hvec3 l_rad = hvec3(min(sun * direct_prescale, vec3(65000.0)));
			if (working_acescg) {
				l_rad = max(hmat3(SCENE_REC709_TO_AP1) * l_rad, hvec3(0.0));
			}
			ange_eval_direct_brdf(
					N, V, L_h, L_size_A, l_rad, half(shadow), half(directional_lights.data[i].specular),
					shading_model, albedo, roughness, r_clamped_px, alpha_px, metallic, f0, f90_px,
					ndotv_brdf, fdv_s5_px, kc_ev_clamped, have_kc_ev, kc_prefactor_px, have_kc_prefactor, g1.b, g2.g, g2.b,
					diffuse_light, direct_specular_light);
#ifdef TILE_SINGLE_DIRECTIONAL_EXIT
		}
		if (single_directional) {
			break;
#endif
		}
	}
#endif // !TILE_PASS_LOCAL

#ifndef TILE_PASS_BASE
	// 2. Z-Binned Unlimited Local Lights (Omni, Spot, Area LTC):
#ifdef TILE_PASS_LOCAL
	{
#else
	uint zbin_count = ange_unified.capsule_and_zbin_counts.w;
	if (zbin_count > 0u && view_dist <= ange_unified.zbin_depth_params.w && (sc_omni_lights(1u) | sc_spot_lights(1u) | sc_area_lights(1u)) != 0u) {
		uint tile_base = ange_tile_base();
		bool single_word = zbin_count <= 32u;
		uint tile_mask0 = single_word ? zbin_grid.data[tile_base] : 1u;
#endif
		float light_angle = ange_shadow_ign(gl_FragCoord.xy, scene_data.taa_frame_count) * (2.0 * M_PI);
		float light_sr = sin(light_angle);
		float light_cr = cos(light_angle);
		uint range = 128u; // Empty (min_slot > max_slot).
		if (tile_mask0 != 0u) {
			int z_slice = int(floor(log2(view_dist) * ange_unified.zbin_depth_params.x + ange_unified.zbin_depth_params.y));
			if (z_slice >= 0 && z_slice < 64) {
				range = zbin_grid.data[128u + uint(z_slice)];
			}
		}
		uint min_slot = range & 0xffffu;
		uint max_slot = range >> 16u;
		bool nonempty = min_slot <= max_slot;
		uint my_w0 = nonempty ? min_slot >> 5u : 0xffffffffu;
		uint my_w1 = nonempty ? max_slot >> 5u : 0u;
#ifdef USE_SUBGROUP_OPS
		// All tiles (and eyes) share one sorted slot table. Only the tile mask
		// and depth interval vary by lane. Empty lanes must not widen the range.
		uint wave_w0 = subgroupBroadcastFirst(subgroupMin(my_w0));
		uint wave_w1 = subgroupBroadcastFirst(subgroupMax(my_w1));
#else
		uint wave_w0 = my_w0;
		uint wave_w1 = my_w1;
#endif
		[[dont_unroll]] for (uint w = wave_w0; w <= wave_w1; w++) {
			uint lane_mask = 0u;
			if (w >= my_w0 && w <= my_w1) {
				lane_mask = single_word ? tile_mask0 : zbin_grid.data[tile_base + w];
				if (w == my_w0) {
					lane_mask &= ~0u << (min_slot & 31u);
				}
				if (w == my_w1) {
					lane_mask &= ~0u >> (31u - (max_slot & 31u));
				}
			}
#ifdef USE_SUBGROUP_OPS
			uint wave_mask = subgroupBroadcastFirst(subgroupOr(lane_mask));
#else
			uint wave_mask = lane_mask;
#endif
			while (wave_mask != 0u) {
				uint bit = uint(findLSB(wave_mask));
				wave_mask &= wave_mask - 1u;
#ifdef USE_SUBGROUP_OPS
				if ((lane_mask & (1u << bit)) == 0u) {
					continue;
				}
#endif
				uint slot = (w << 5u) + bit;
				uint packed = zbin_grid.data[slot];
				uint ltype = packed >> 30u;
				uint idx = packed & 0x3FFFFFFFu;

				bool eval_punctual = false;
				hvec3 p_ldir = hvec3(0.0);
				half p_sz = half(0.0);
				hvec3 p_radiance = hvec3(0.0);
				half p_att_shadow = half(0.0);
				half p_spec_amount = half(0.0);

				if (sc_omni_lights(1u) != 0u && ltype == 0u) {
					vec3 rel = omni_lights.data[idx].position - vertex;
					float dist_sq = dot(rel, rel);
					float inv_r = omni_lights.data[idx].inv_radius;
					if (inv_r <= 0.0 || dist_sq * (inv_r * inv_r) >= 1.0 || dist_sq <= 1e-8) {
						continue;
					}
					bool has_soft_size = sc_use_light_soft_shadows() && omni_lights.data[idx].size > 0.0;
					if (one_sided && !has_soft_size && dot(N_f, rel) <= 0.0) {
						continue;
					}
					float inv_dist = inversesqrt(dist_sq);
					float dist = dist_sq * inv_dist;
					vec3 ldir = rel * inv_dist;
					float sz = 0.0;
					if (has_soft_size) {
						float t = omni_lights.data[idx].size / max(0.001, dist);
						sz = max(1.0 - inversesqrt(1.0 + t * t), 0.0);
						if (one_sided && dot(N_f, ldir) + sz <= 0.0) {
							continue;
						}
					}
					if (check_receiver_mask && (omni_lights.data[idx].mask & receiver_mask) == 0u) {
						continue;
					}
					float att = ange_omni_attenuation_sq(dist_sq, dist, inv_r, omni_lights.data[idx].attenuation);
					if (att > 1e-4) {
						float shadow = 1.0;
						if ((tile_view_features & TILE_OMNI_SHADOWS) != 0u && (flags & ANGE_GBUF_FLAG_SHADOWS_DISABLED) == 0u && omni_lights.data[idx].shadow_opacity > 0.001) {
							vec2 texel_sz = scene_data.shadow_atlas_pixel_size;
							vec4 uv_rect = omni_lights.data[idx].atlas_rect;
							uv_rect.xy += texel_sz;
							uv_rect.zw -= texel_sz * 2.0;
							vec2 flip_ofs = omni_lights.data[idx].direction.xy;
							vec3 local_v = (omni_lights.data[idx].shadow_matrix * vec4(vertex, 1.0)).xyz;
							float slen = max(length(local_v), 1e-5);
							vec3 sdir = local_v / slen;
							vec3 local_n = normalize(mat3(omni_lights.data[idx].shadow_matrix) * N_f);
							vec3 nbias = local_n * omni_lights.data[idx].shadow_normal_bias * (1.0 - abs(dot(local_n, sdir)));
							vec3 ssample = normalize(sdir + nbias);
							if (ssample.z >= 0.0) {
								uv_rect.xy += flip_ofs;
								flip_ofs *= -1.0;
							}
							ssample.z = 1.0 + abs(ssample.z);
							vec2 pos = ssample.xy / ssample.z;
							float sdepth = 1.0 - (slen - omni_lights.data[idx].shadow_bias) * omni_lights.data[idx].inv_radius;
							shadow = mix(1.0, ange_sample_omni_dp_pcf(shadow_atlas, omni_lights.data[idx].soft_shadow_scale / ssample.z, pos, uv_rect, flip_ofs, sdepth, light_sr, light_cr), omni_lights.data[idx].shadow_opacity);
						}
						float att_shadow = att * shadow;
						if (att_shadow > 1e-5) {
							vec3 radiance = omni_lights.data[idx].color;
							if (sc_use_light_projector() && omni_lights.data[idx].projector_rect != vec4(0.0)) {
								radiance *= sample_omni_projector(idx, vertex, dv_dx, dv_dy);
							}
							eval_punctual = true;
							p_ldir = hvec3(ldir);
							p_sz = half(sz);
							p_radiance = hvec3(min(radiance * direct_prescale, vec3(65000.0)));
							p_att_shadow = half(min(att_shadow, 65000.0));
							p_spec_amount = half(omni_lights.data[idx].specular_amount);
						}
					}
				} else if (sc_spot_lights(1u) != 0u && ltype == 1u) {
					vec3 rel = spot_lights.data[idx].position - vertex;
					float dist_sq = dot(rel, rel);
					float inv_r = spot_lights.data[idx].inv_radius;
					if (inv_r <= 0.0 || dist_sq * (inv_r * inv_r) >= 1.0 || dist_sq <= 1e-8) {
						continue;
					}
					bool has_soft_size = sc_use_light_soft_shadows() && spot_lights.data[idx].size > 0.0;
					if (one_sided && !has_soft_size && dot(N_f, rel) <= 0.0) {
						continue;
					}
					float cone_angle = spot_lights.data[idx].cone_angle;
					vec3 dir = spot_lights.data[idx].direction;
					if (cone_angle >= 0.0) {
						// Keep a rounding margin at the rim. The normalized test below
						// remains authoritative for grazing rays and wide cones.
						float neg_dot = -dot(rel, dir);
						float upper_dot = neg_dot + 4e-6 * max(abs(rel.x), max(abs(rel.y), abs(rel.z)));
						if (upper_dot <= 0.0 || upper_dot * upper_dot <= cone_angle * cone_angle * dist_sq) {
							continue;
						}
					}
					float inv_dist = inversesqrt(dist_sq);
					vec3 ldir = rel * inv_dist;
					float cos_angle = dot(-ldir, dir);
					if (cos_angle <= cone_angle) {
						continue;
					}
					float dist = dist_sq * inv_dist;
					float sz = 0.0;
					if (has_soft_size) {
						float t = spot_lights.data[idx].size / max(0.001, dist);
						sz = max(1.0 - inversesqrt(1.0 + t * t), 0.0);
						if (one_sided && dot(N_f, ldir) + sz <= 0.0) {
							continue;
						}
					}
					if (check_receiver_mask && (spot_lights.data[idx].mask & receiver_mask) == 0u) {
						continue;
					}
					float att = ange_omni_attenuation_sq(dist_sq, dist, inv_r, spot_lights.data[idx].attenuation);
					float srim = max(1e-4, (1.0 - cos_angle) / max(1.0 - cone_angle, 1e-4));
					float cone_attenuation = spot_lights.data[idx].cone_attenuation;
					att *= 1.0 - (cone_attenuation == 1.0 ? srim : pow(srim, cone_attenuation));
					if (att > 1e-4) {
						float shadow = 1.0;
						if ((tile_view_features & TILE_SPOT_SHADOWS) != 0u && (flags & ANGE_GBUF_FLAG_SHADOWS_DISABLED) == 0u && spot_lights.data[idx].shadow_opacity > 0.001) {
							vec3 nbias = geo_N * dist * spot_lights.data[idx].shadow_normal_bias * (1.0 - abs(dot(geo_N, ldir)));
							vec4 splane = spot_lights.data[idx].shadow_matrix * vec4(vertex + nbias, 1.0);
							splane.z += spot_lights.data[idx].shadow_bias;
							splane /= max(splane.w, 1e-6);
							vec3 suv = vec3(splane.xy * spot_lights.data[idx].atlas_rect.zw + spot_lights.data[idx].atlas_rect.xy, splane.z);
							vec2 depth_gradient = ange_spot_depth_gradient(idx, geo_N, nbias - rel, dist, cone_angle);
							shadow = mix(1.0, ange_sample_local_pcf(shadow_atlas, spot_lights.data[idx].soft_shadow_scale * scene_data.shadow_atlas_pixel_size, suv, depth_gradient, spot_lights.data[idx].atlas_rect, light_sr, light_cr), spot_lights.data[idx].shadow_opacity);
						}
						float att_shadow = att * shadow;
						if (att_shadow > 1e-5) {
							vec3 radiance = spot_lights.data[idx].color;
							if (sc_use_light_projector() && spot_lights.data[idx].projector_rect != vec4(0.0)) {
								radiance *= sample_spot_projector(idx, vertex, dv_dx, dv_dy);
							}
							eval_punctual = true;
							p_ldir = hvec3(ldir);
							p_sz = half(sz);
							p_radiance = hvec3(min(radiance * direct_prescale, vec3(65000.0)));
							p_att_shadow = half(min(att_shadow, 65000.0));
							p_spec_amount = half(spot_lights.data[idx].specular_amount);
						}
					}
#ifdef TILE_AREA_LIGHTS
				} else if (sc_area_lights(1u) != 0u && ltype == 2u) {
					vec3 aw = area_lights.data[idx].area_width;
					vec3 ah = area_lights.data[idx].area_height;
					if (dot(aw, aw) > 1e-6 && dot(ah, ah) > 1e-6 && dot(area_lights.data[idx].direction, vertex - area_lights.data[idx].position) > 0.0) {
						float a_half = length(aw) * 0.5;
						float b_half = length(ah) * 0.5;
						vec3 l2v = vertex - area_lights.data[idx].position;
						vec3 p_loc = vec3(dot(l2v, normalize(aw)), dot(l2v, normalize(ah)), dot(l2v, -area_lights.data[idx].direction));
						vec3 cp = vec3(clamp(p_loc.x, -a_half, a_half), clamp(p_loc.y, -b_half, b_half), 0.0);
						float adist = length(cp - p_loc);
						float att_raw = ange_omni_attenuation(adist, area_lights.data[idx].inv_radius, area_lights.data[idx].attenuation);
						float att_ltc = att_raw * adist * adist;
						if (att_raw > 1e-4) {
							if (check_receiver_mask && (area_lights.data[idx].mask & receiver_mask) == 0u) {
								continue;
							}
							if (sc_tile_area_shadows() && (flags & ANGE_GBUF_FLAG_SHADOWS_DISABLED) == 0u && area_lights.data[idx].shadow_opacity > 0.001) {
								att_ltc *= ange_area_shadow(idx, vertex, geo_N, light_sr, light_cr);
								// Even tiny positive weights can contribute with HDR radiance.
								if (att_ltc == 0.0) {
									// Preserve the LTC accumulator clamp on earlier lights.
									direct_specular_light = min(direct_specular_light, hvec3(65000.0));
									continue;
								}
							}
							vec3 hw = aw * 0.5;
							vec3 hh = ah * 0.5;
							vec3 pt0 = area_lights.data[idx].position - hw - hh - vertex;
							vec3 pt1 = area_lights.data[idx].position + hw - hh - vertex;
							vec3 pt2 = area_lights.data[idx].position + hw + hh - vertex;
							vec3 pt3 = area_lights.data[idx].position - hw + hh - vertex;
							float ltc_diff = 0.0;
							vec3 ltc_diff_tex = vec3(1.0);
							float ltc_spec = 0.0;
							vec3 ltc_spec_tex = vec3(1.0);
							vec2 ltc_fres = vec2(0.0);
							vec4 area_rect = (tile_view_features & TILE_AREA_TEXTURE) != 0u ? area_lights.data[idx].projector_rect : vec4(0.0);
							float max_mip = area_lights.data[idx].cone_angle;
							vec3 radiance = area_lights.data[idx].color * (att_ltc * direct_prescale);
							if (working_acescg) {
								radiance = max(SCENE_REC709_TO_AP1 * radiance, vec3(0.0));
							}
							vec3 area_specular = vec3(0.0);
							float base_transmission = 1.0;
							vec3 V_f = vec3(V);
							vec3 f0_f = vec3(f0);
							float f90_f = float(f90_px);
#ifdef TILE_EXTENDED_SHADING
							uint lobe_count = has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT && g1.b > half(0.0) ? 2u : 1u;
							[[dont_unroll]] for (uint lobe = 0u; lobe < lobe_count; lobe++) {
								float lobe_roughness = lobe == 0u ? max(float(roughness), 0.045) : sqrt(mix(0.001, 0.1, float(g2.g)));
								ltc_evaluate_specular(N_f, V_f, lobe_roughness, pt0, pt1, pt2, pt3, area_rect, max_mip, area_light_atlas, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP, SAMPLER_LINEAR_CLAMP, ltc_lut1, ltc_lut2, ltc_spec, ltc_fres, ltc_spec_tex);
								if (lobe == 0u) {
									area_specular = ltc_spec * ltc_spec_tex * (f0_f * max(ltc_fres.x, 0.0) + (f90_f - f0_f) * max(ltc_fres.y, 0.0));
								} else {
									float fresnel = clamp(dot(vec2(0.04, 0.96), max(ltc_fres, vec2(0.0))) * float(g1.b), 0.0, 1.0);
									base_transmission = 1.0 - fresnel;
									area_specular = mix(area_specular, ltc_spec * ltc_spec_tex, fresnel);
								}
							}
#else
							ltc_evaluate_specular(N_f, V_f, max(float(roughness), 0.045), pt0, pt1, pt2, pt3, area_rect, max_mip, area_light_atlas, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP, SAMPLER_LINEAR_CLAMP, ltc_lut1, ltc_lut2, ltc_spec, ltc_fres, ltc_spec_tex);
							area_specular = ltc_spec * ltc_spec_tex * (f0_f * max(ltc_fres.x, 0.0) + (f90_f - f0_f) * max(ltc_fres.y, 0.0));
#endif
							ltc_evaluate(N_f, V_f, mat3(1.0), pt0, pt1, pt2, pt3, area_rect, max_mip, area_light_atlas, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP, ltc_diff, ltc_diff_tex);
							diffuse_light += hvec3(min(ltc_diff * ltc_diff_tex * radiance * base_transmission, vec3(65000.0)));
							direct_specular_light = min(direct_specular_light + hvec3(min(area_specular * radiance * area_lights.data[idx].specular_amount, vec3(65000.0))), hvec3(65000.0));
						}
					}
#endif
				}
				if ((sc_omni_lights(1u) | sc_spot_lights(1u)) != 0u && eval_punctual) {
					if (working_acescg) {
						p_radiance = max(hmat3(SCENE_REC709_TO_AP1) * p_radiance, hvec3(0.0));
					}
					ange_eval_direct_brdf(
							N, V, p_ldir, p_sz, p_radiance, p_att_shadow, p_spec_amount,
							shading_model, albedo, roughness, r_clamped_px, alpha_px, metallic, f0, f90_px,
							ndotv_brdf, fdv_s5_px, kc_ev_clamped, have_kc_ev, kc_prefactor_px, have_kc_prefactor, g1.b, g2.g, g2.b,
							diffuse_light, direct_specular_light);
				}
			}
		}
	}
#endif // !TILE_PASS_BASE

	// Fold direct diffuse & specular into one vector before GI to shrink live register footprint.
	hvec3 direct_lit = diffuse_light * albedo * (half(1.0) - metallic) + direct_specular_light;
#endif // !TILE_PASS_SHARP_REFL && !TILE_PASS_INDIRECT

#if defined(TILE_PASS_LOCAL) || defined(TILE_PASS_DIR)
	// Evaluate exact direct_ao inline only for surfaces with ao_light_affect > 0 so split
	// passes blend with plain ADD (ONE, ONE) on alpha-less B10G11R11F and RGBA16F alike.
	half direct_ao = half(1.0);
	if (ao_light_affect > half(0.001)) {
		vec3 wp_ao = ange_inv_view_point(vertex);
		float cap_ao = (tile_view_features & TILE_CAPSULE_AO) != 0u
				? ange_eval_capsule_ambient_ao(wp_ao, vec3(ange_inv_view_dir_h(N)))
				: 1.0;
		float comb_ao = float(mat_ao) * cap_ao;
		if ((flags & ANGE_GBUF_FLAG_AMBIENT_DISABLED) == 0u) {
			if ((tile_view_features & TILE_SCREEN_GI) != 0u) {
				vec4 clip_ao = ange_unified.view_to_prev_clip * vec4(vertex, 1.0);
				comb_ao *= ange_sample_screen_ao_only_clip(wp_ao, clip_ao);
			}
			comb_ao = clamp(comb_ao, 0.04, 1.0);
		}
		direct_ao = mix(half(1.0), half(comb_ao), ao_light_affect);
	}
	vec3 local_out = (vec3(direct_lit) * (float(direct_ao) * view_pre_exp_f * inv_direct_prescale)) / float(sc_luminance_multiplier());
	frag_lighting = vec4(clamp(local_out, vec3(0.0), vec3(65000.0)), 1.0);
#else
	// 3. Zero-Bake Real-Time Hybrid GI + Multi-Bounce Colored AO + Sky/Probe Specular IBL:
#ifndef TILE_PASS_SHARP_REFL
	hvec3 ambient_light = hvec3(0.0);
#endif
	hvec3 indirect_specular_light = hvec3(0.0);
	hvec3 world_normal = hvec3(0.0, 1.0, 0.0);
	const bool need_world_pos_features = (tile_view_features & (TILE_WORLD_GI | TILE_VOXEL_LOBE_C0 | TILE_SCREEN_GI | TILE_WORLD_REFLECTIONS | TILE_CAPSULE_AO)) != 0u;
	bool need_world_space = (flags & ANGE_GBUF_FLAG_AMBIENT_DISABLED) == 0u || (tile_view_features & TILE_CAPSULE_AO) != 0u;
	if (need_world_space) {
		if (need_world_pos_features && !have_world_pos) {
			world_pos = ange_inv_view_point(vertex);
		}
		if ((tile_view_features & TILE_SCREEN_GI) != 0u && !have_prev_clip) {
			prev_clip_pos = ange_unified.view_to_prev_clip * vec4(vertex, 1.0);
			have_prev_clip = true;
		}
#ifndef EXPORT_NORMAL_ROUGHNESS
		world_normal = ange_inv_view_dir_h(N);
#endif
	}
#ifdef EXPORT_NORMAL_ROUGHNESS
	world_normal = ange_inv_view_dir_h(N);
#endif
	half capsule_ambient_ao = (tile_view_features & TILE_CAPSULE_AO) != 0u ? half(ange_eval_capsule_ambient_ao(world_pos, vec3(world_normal))) : half(1.0);
	half combined_ao = mat_ao * capsule_ambient_ao;
	if ((flags & ANGE_GBUF_FLAG_AMBIENT_DISABLED) == 0u) {
		vec3 gi_diffuse_irr_f = vec3(0.0);
		vec3 world_bent_n_f = vec3(world_normal);
		float sky_vis_f = 1.0;
		float combined_ao_f = float(combined_ao);
		vec4 aperture, rough_surface;
		vec3 colored_ao_f;
		ange_evaluate_hybrid_gi_clip(
				world_pos,
				have_prev_clip,
				prev_clip_pos,
				vec3(world_normal),
				float(mat_ao),
				float(capsule_ambient_ao),
				vec3(albedo),
				gi_diffuse_irr_f,
				world_bent_n_f,
				sky_vis_f,
				combined_ao_f,
				aperture, rough_surface, colored_ao_f);
		hvec3 world_bent_n = hvec3(world_bent_n_f);
		half sky_vis = half(sky_vis_f);
		combined_ao = half(combined_ao_f);
#ifndef TILE_PASS_SHARP_REFL
		hvec3 gi_diffuse_irr = hvec3(gi_diffuse_irr_f);
		hvec3 colored_ao = hvec3(colored_ao_f);

		// Combine ANGE's sky octmap + sculptural hemisphere shaping along GI bent-normal with real-time multi-bounce GI:
		hvec3 base_env_amb = hvec3(0.0);
		if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT) && sc_scene_use_ambient_cubemap()) {
			half sky_mix = half(scene_data.ambient_color_sky_mix);
			hvec3 flat_amb = hvec3(0.0);
			if (sky_mix < half(1.0 - 1e-4)) {
				half bent_hemi = clamp(world_bent_n.y * half(0.5) + half(0.5), half(0.0), half(1.0));
				flat_amb = hvec3(scene_data.ambient_light_color_energy.rgb) * mix(hvec3(0.80, 0.76, 0.72), hvec3(1.03, 1.04, 1.06), bent_hemi);
			}
			if (sky_mix > half(1e-4)) {
				// Preserve the FP16 view-space rounding before the FP32 sky rotation.
				hvec3 bent_view_n = ange_view_dir_h(world_bent_n);
				vec3 amb_dir = scene_data.radiance_inverse_xform * vec3(bent_view_n);
#ifdef USE_RADIANCE_OCTMAP_ARRAY
				hvec3 oct_amb = hvec3(sample_sky_radiance(amb_dir, MAX_ROUGHNESS_LOD, 0.0).rgb);
#else
				hvec3 oct_amb = hvec3(sample_sky_radiance(amb_dir, 0.0, MAX_ROUGHNESS_LOD).rgb);
#endif
				oct_amb *= half(scene_data.IBL_exposure_normalization * scene_data.ambient_light_color_energy.a);
				base_env_amb = (sky_mix >= half(1.0 - 1e-4)) ? oct_amb : mix(flat_amb, oct_amb, sky_mix);
			} else {
				base_env_amb = flat_amb;
			}
			gi_diffuse_irr += hvec3(ange_sky_irradiance(vec3(base_env_amb), float(sky_vis), aperture)) * colored_ao;
		} else if (!ange_world_gi_enabled() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)) {
			base_env_amb = hvec3(scene_data.ambient_light_color_energy.rgb);
			gi_diffuse_irr += hvec3(ange_sky_irradiance(vec3(base_env_amb), float(sky_vis), aperture)) * colored_ao;
		}
		// When both world bounce and screen bounce are disabled (e.g. mobile direct_ibl / low profile),
		// downward and anti-solar surfaces lose sunlit ground bounce and crush to near-black.
		// Add a lightweight daytime ground-hemisphere bounce approximation scaled by sun elevation and AO.
		// Check scene_data.directional_light_count rather than sc_directional_lights(...), which
		// TILE_PASS_INDIRECT (Adreno TILE_SPLIT_FINE) specializes to SHADER_COUNT_NONE.
		if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT) && !ange_world_gi_enabled() && ange_lighting_disabled(ANGE_NO_WORLD_BOUNCE | ANGE_NO_SCREEN_BOUNCE) && scene_data.directional_light_count > 0u) {
			float sun_up = clamp(ange_inv_view_dir(directional_lights.data[0].direction).y, 0.0, 1.0);
			if (sun_up > 0.001 && directional_lights.data[0].energy > 0.0) {
				float ground_hemi = clamp(0.55 - 0.47 * float(world_normal.y), 0.08, 1.0);
				vec3 sun_bounce = directional_lights.data[0].color * directional_lights.data[0].energy * (sun_up * 0.11 * ground_hemi) * vec3(1.0, 0.93, 0.84);
				gi_diffuse_irr += hvec3(min(sun_bounce, vec3(65000.0))) * colored_ao;
			}
		}
		if (working_acescg) {
			gi_diffuse_irr = max(hmat3(SCENE_REC709_TO_AP1) * gi_diffuse_irr, hvec3(0.0));
		}
		ambient_light = gi_diffuse_irr * albedo * (half(1.0) - metallic);
#endif

		// Resolve local coverage before fetching sky radiance.
#if defined(TILE_EXTENDED_SHADING) && !defined(TILE_PASS_SHARP_REFL)
		bool has_coat_spec = (has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT && g1.b > half(0.001));
#else
		const bool has_coat_spec = false;
#endif
		hvec3 raw_ref_vec = hvec3(0.0);
		bool use_specular_occlusion = (flags & ANGE_GBUF_FLAG_SPECULAR_OCCLUSION_DISABLED) == 0u;
		hvec3 world_ref_vec = hvec3(0.0, 1.0, 0.0);
		uint count = 0u;
		half ndotv = ndotv_px;
		half material_visibility = use_specular_occlusion ? mat_ao : half(1.0);
		if (eval_base_spec || has_coat_spec) {
			raw_ref_vec = reflect(-V, N);
			if ((tile_view_features & TILE_WORLD_REFLECTIONS) != 0u || use_specular_occlusion) {
				world_ref_vec = ange_inv_view_dir_h(raw_ref_vec);
			}
			count = sc_reflection_probes(min(tile_lighting.probe_count, 8u));
		}

		if (eval_base_spec) {
			hvec3 ref_vec = normalize(mix(raw_ref_vec, N, roughness * roughness));
			half horizon = min(half(1.0) + dot(ref_vec, N), half(1.0));
			half horizon2 = horizon * horizon;

			vec4 local_reflection_f = vec4(0.0);
			float ibl_lod = float(sqrt(roughness)) * MAX_ROUGHNESS_LOD;
			[[dont_unroll]] for (uint i = 0u; i < count && local_reflection_f.a < 1.0; i++) {
				ange_accumulate_reflection(tile_lighting.probe_count - 1u - i, vertex, vec3(ref_vec), ibl_lod, local_reflection_f);
			}
			if (local_reflection_f.a > 0.0 && use_specular_occlusion) {
				local_reflection_f.rgb *= float(ange_contact_specular_occlusion_h(ndotv, combined_ao, roughness));
			}
#ifdef TILE_WORLD_REFLECTIONS_ENABLED
			if ((tile_view_features & TILE_WORLD_REFLECTIONS) != 0u) {
				ange_reflect_world(world_pos, vec3(world_normal), vec3(world_ref_vec), float(roughness), base_f0, view_reflectance, float(material_visibility), rough_surface, local_reflection_f);
			}
#endif
			hvec4 local_reflection = hvec4(local_reflection_f);
			if (local_reflection.a < half(1.0)) {
				if (sc_scene_use_reflection_cubemap()) {
					vec3 sky_ref = scene_data.radiance_inverse_xform * vec3(ref_vec);
#ifdef USE_RADIANCE_OCTMAP_ARRAY
					float lod_i;
					half blend = half(modf(ibl_lod, lod_i));
					vec3 sky_a, sky_b;
					ange_sky_layers(sky_ref, lod_i, blend > half(0.0), sky_a, sky_b);
					indirect_specular_light = blend > half(0.0) ? mix(hvec3(sky_a), hvec3(sky_b), blend) : hvec3(sky_a);
#else
					indirect_specular_light = hvec3(sample_sky_radiance(sky_ref, 0.0, ibl_lod).rgb);
#endif
					indirect_specular_light *= half(scene_data.IBL_exposure_normalization * scene_data.ambient_light_color_energy.a) * horizon2;
				} else {
					indirect_specular_light = hvec3(ange_unified.flat_reflection.rgb) * horizon2;
				}
			}

			// Lazarov env BRDF + Kulla-Conty IBL multi-scattering + Bent-Normal Specular Cone Occlusion (native FP16):
			const hvec4 c0 = hvec4(-1.0, -0.0275, -0.572, 0.022);
			const hvec4 c1 = hvec4(1.0, 0.0425, 1.04, -0.04);
			hvec4 r_env = roughness * c0 + c1;
			half a004 = min(r_env.x * r_env.x, exp2(half(-9.28) * ndotv)) * r_env.x + r_env.y;
			hvec2 env_ab = hvec2(-1.04, 1.04) * a004 + r_env.zw;
			hvec3 single_ibl_brdf = env_ab.x * f0 + env_ab.y * clamp(half(50.0) * f0.g, metallic, half(1.0));
			hvec2 kc_ev = (roughness >= half(0.045) && have_kc_ev)
					? kc_ev_clamped
					: hvec2(textureLod(sampler2D(kulla_conty_lut, SAMPLER_LINEAR_CLAMP), vec2(clamp(float(ndotv), 0.01, 0.99), clamp(float(roughness), 0.01, 0.99)), 0.0).rg);
			hvec3 multi_ibl_boost = f0 * (max(half(1.0) - kc_ev.r, half(0.0)) * half(0.65));

			if (local_reflection.a < half(1.0) && use_specular_occlusion) {
				half spec_occ = ange_compute_specular_occlusion_h(ndotv, combined_ao, roughness, world_ref_vec, world_bent_n, sky_vis, half(ange_unified.gi_params0.w));
				indirect_specular_light *= spec_occ;
			}

			hvec3 combined_spec_env = indirect_specular_light * (half(1.0) - local_reflection.a) + local_reflection.rgb * horizon2;
			if (working_acescg) {
				combined_spec_env = max(hmat3(SCENE_REC709_TO_AP1) * combined_spec_env, hvec3(0.0));
			}
			indirect_specular_light = combined_spec_env * (single_ibl_brdf + multi_ibl_boost);
		}

#if defined(TILE_EXTENDED_SHADING) && !defined(TILE_PASS_SHARP_REFL)
		// Clearcoat IBL top layer:
		if (has_clearcoat && shading_model == ANGE_SHADING_CLEARCOAT && g1.b > half(0.001)) {
			half cc_f = mix(half(0.04), half(1.0), ange_schlick5_h(ndotv)) * g1.b;
			ambient_light *= (half(1.0) - cc_f);
			indirect_specular_light *= (half(1.0) - cc_f);
			hvec3 cc_direction = raw_ref_vec;
			half cc_roughness = mix(half(0.001), half(0.1), g2.g);
			float cc_lod = float(sqrt(cc_roughness)) * MAX_ROUGHNESS_LOD;
			vec4 local_coat_f = vec4(0.0);
			[[dont_unroll]] for (uint i = 0u; i < count && local_coat_f.a < 1.0; i++) {
				ange_accumulate_reflection(tile_lighting.probe_count - 1u - i, vertex, vec3(cc_direction), cc_lod, local_coat_f);
			}
			if (local_coat_f.a > 0.0 && use_specular_occlusion) {
				local_coat_f.rgb *= float(ange_contact_specular_occlusion_h(ndotv, combined_ao, cc_roughness));
			}
#ifdef TILE_WORLD_REFLECTIONS_ENABLED
			if ((tile_view_features & TILE_WORLD_REFLECTIONS) != 0u) {
				ange_reflect_world(world_pos, vec3(world_normal), vec3(world_ref_vec), float(cc_roughness), 0.04 * float(g1.b), float(cc_f), float(material_visibility), vec4(0.0), local_coat_f);
			}
#endif
			hvec4 local_coat = hvec4(local_coat_f);
			if (local_coat.a > half(0.0)) {
				indirect_specular_light += (working_acescg ? max(hmat3(SCENE_REC709_TO_AP1) * local_coat.rgb, hvec3(0.0)) : local_coat.rgb) * cc_f;
			}
			if (local_coat.a < half(1.0) && sc_scene_use_reflection_cubemap()) {
				vec3 cc_ref = scene_data.radiance_inverse_xform * vec3(cc_direction);
#ifdef USE_RADIANCE_OCTMAP_ARRAY
				hvec3 cc_ibl = hvec3(sample_sky_radiance(cc_ref, floor(cc_lod), 0.0).rgb);
#else
				hvec3 cc_ibl = hvec3(sample_sky_radiance(cc_ref, 0.0, cc_lod).rgb);
#endif
				if (working_acescg) {
					cc_ibl = max(hmat3(SCENE_REC709_TO_AP1) * cc_ibl, hvec3(0.0));
				}
				indirect_specular_light += cc_ibl * half(scene_data.IBL_exposure_normalization * scene_data.ambient_light_color_energy.a) * (cc_f * (half(1.0) - local_coat.a));
			} else if (!sc_scene_use_reflection_cubemap() && local_coat.a < half(1.0)) {
				hvec3 flat_cc = working_acescg ? max(hmat3(SCENE_REC709_TO_AP1) * hvec3(ange_unified.flat_reflection.rgb), hvec3(0.0)) : hvec3(ange_unified.flat_reflection.rgb);
				indirect_specular_light += flat_cc * (cc_f * (half(1.0) - local_coat.a));
			}
		}
#endif
	}

#ifndef TILE_PASS_SHARP_REFL
#ifdef TILE_PASS_INDIRECT
	vec3 lit_radiance = vec3(ambient_light + indirect_specular_light);
	vec3 out_rgb = lit_radiance / float(sc_luminance_multiplier());
#else
	// Direct-light AO (preserves self-occlusion inside deep tree canopies & rock crevices!):
	half direct_ao = mix(half(1.0), combined_ao, ao_light_affect);
	vec3 lit_radiance = vec3(ambient_light + indirect_specular_light) + (vec3(direct_lit) * (float(direct_ao) * inv_direct_prescale));
	vec3 out_rgb = lit_radiance / float(sc_luminance_multiplier());
#endif
#endif

#if !defined(TILE_PASS_INDIRECT)
	// 4. Unified Single-Pass Height Fog & Aerial Perspective Transport:
	// A proven submerged view has no outer air path. Upward exits still integrate air in the medium.
#if !defined(TILE_PASS_BASE) && !defined(TILE_PASS_SHARP_REFL)
	vec2 wl_bounds = vec2(0.0);
	bool full_underwater = (tile_view_features & TILE_CAMERA_WATER_SUBMERGED) != 0u;
	if (!full_underwater && (tile_view_features & TILE_CAMERA_WATER) != 0u && ange_unified.water_extinction.w != 0.0) {
		wl_bounds = camera_water_bounds();
		full_underwater = water_view_fully_submerged_bounds(wl_bounds);
	}
#else
	const bool full_underwater = false;
#endif
	float view_ray_len2 = dot(view_seg, view_seg);
	float view_ray_inv = inversesqrt(max(view_ray_len2, 1e-20));
	float view_ray_len = view_ray_len2 * view_ray_inv;
	vec3 view_ray_dir = view_seg * view_ray_inv;
	vec3 fog_alpha = vec3(1.0);
	if ((flags & ANGE_GBUF_FLAG_FOG_DISABLED) == 0u && !full_underwater) {
		vec4 legacy_fog = vec4(0.0);
		bool use_native_hfog = false;
#ifdef TILE_NATIVE_FOG
		AirSegment native_hfog = air_identity();

		if (scene_data.air.froxel_params.x > 0.0 && scene_data.height_fog.control.w > 0.0) {
			use_native_hfog = true;
			native_hfog = scene_data.height_fog_view.x > 0.0
					? native_near_fog(vertex)
					: native_near_fog_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_origin, view_ray_dir, view_ray_len, -vertex.z);
			if (scene_data.height_fog.options.z == 0.0 && !sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
				legacy_fog = ange_legacy_fog_process(vertex);
				native_hfog = air_compose(native_hfog, air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a)));
			}
		} else if ((tile_view_features & TILE_NATIVE_HEIGHT_FOG) != 0u && scene_data.height_fog.options.z > 0.0) {
			use_native_hfog = true;
			native_hfog = air_from_fog(scene_data.height_fog_view.x > 0.0
							? native_height_fog_process(vertex)
							: native_height_fog_process_ray(view_origin, view_ray_dir, view_ray_len));
		} else if (!sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
			legacy_fog = ange_legacy_fog_process(vertex);
		}

		if ((tile_view_features & TILE_AERIAL_PERSPECTIVE) != 0u && native_ap_enabled()) {
			AirSegment ap = scene_data.height_fog_view.x > 0.0
					? native_ap_process(vertex)
					: native_ap_process_ray(gl_FragCoord.xy * scene_data.screen_pixel_size, view_ray_len);
			if (!use_native_hfog) {
				native_hfog = air_from_fog(vec4(legacy_fog.rgb * legacy_fog.a / max(scene_data.emissive_exposure_normalization, 1e-8), 1.0 - legacy_fog.a));
			}
			native_hfog = air_compose(native_hfog, ap);
			if (scene_data.aerial_perspective.z > 0.0) {
				native_hfog = ap;
			}
			use_native_hfog = true;
		}

		if (use_native_hfog) {
			float air_debug = (tile_view_features & TILE_FOG_DEBUG) == 0u ? 0.0 : (scene_data.aerial_perspective.z > 0.0 ? scene_data.aerial_perspective.z : scene_data.height_fog.options.y);
			fog_alpha = (air_debug == 1.0 || air_debug == 2.0) ? vec3(0.0) : native_hfog.transmittance;
#ifndef TILE_PASS_SHARP_REFL
			vec3 fog_rgb = working_acescg ? max(SCENE_REC709_TO_AP1 * native_hfog.inscatter, vec3(0.0)) : native_hfog.inscatter;
			vec3 fog_L = fog_rgb * scene_data.emissive_exposure_normalization / float(sc_luminance_multiplier());
			out_rgb = out_rgb * fog_alpha + fog_L;
			if (air_debug == 1.0) {
				out_rgb = vec3(native_hfog.transmittance) / float(sc_luminance_multiplier());
			} else if (air_debug == 2.0) {
				out_rgb = fog_rgb / float(sc_luminance_multiplier());
			}
#endif
		}
#else
		if (!sc_disable_fog() && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
			legacy_fog = ange_legacy_fog_process(vertex);
		}
#endif
		if (!use_native_hfog && legacy_fog.a > 0.0) {
			fog_alpha = vec3(1.0 - legacy_fog.a);
#ifndef TILE_PASS_SHARP_REFL
			vec3 fog_rgb = working_acescg ? max(SCENE_REC709_TO_AP1 * legacy_fog.rgb, vec3(0.0)) : legacy_fog.rgb;
			out_rgb = (lit_radiance * fog_alpha + fog_rgb * legacy_fog.a) / float(sc_luminance_multiplier());
#endif
		}
	}

#ifdef TILE_PASS_SHARP_REFL
	vec3 out_rgb = (vec3(indirect_specular_light) / float(sc_luminance_multiplier())) * fog_alpha;
#elif !defined(TILE_PASS_BASE)
	if ((tile_view_features & TILE_CAMERA_WATER) != 0u) {
		if (ange_unified.water_extinction.w != 0.) {
			CameraWaterTransport w = camera_water_transport_ray_submerged(vertex, view_ray_dir, view_ray_len, (flags & ANGE_GBUF_FLAG_FOG_DISABLED) == 0u, full_underwater);
			if (working_acescg) {
				w.inscatter = max(SCENE_REC709_TO_AP1 * w.inscatter, vec3(0.0));
			}
			if (full_underwater) {
				out_rgb = camera_water_color(lit_radiance, w) / float(sc_luminance_multiplier());
			} else if (w.coverage > 0.0) {
				vec3 wet_rgb = camera_water_color(lit_radiance, w) / float(sc_luminance_multiplier());
				out_rgb = mix(out_rgb, wet_rgb, w.coverage);
			}
			if (!full_underwater || ange_unified.water_reflection_params.w > 0.0) {
				out_rgb = camera_water_lens_with_d_bounds(out_rgb, w.water_d, wl_bounds);
			}
		} else {
			out_rgb = camera_water_lens(out_rgb);
		}
	}
#endif
#endif // !TILE_PASS_INDIRECT
#ifdef EXPORT_NORMAL_ROUGHNESS
	compact_normal = ange_compact_normal(world_normal, roughness, flags);
#endif
#if defined(TILE_PASS_BASE) && !defined(TILE_PASS_INDIRECT)
	float out_alpha = clamp(float(direct_ao) * fog_alpha.x, 0.0, 1.0);
#else
	const float out_alpha = 0.0;
#endif
	frag_lighting = vec4(clamp(out_rgb * view_pre_exposure(ViewIndex), vec3(0.0), vec3(65000.0)), out_alpha);
#endif // TILE_PASS_LOCAL || TILE_PASS_DIR
}
#endif // TILE_PASS_FOG / TILE_PASS_FOG_COMPOSE
