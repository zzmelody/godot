// Cascaded directional shadows and grounded capsule ambient occlusion.

float ange_shadow_ign(vec2 frag_xy, float taa_frame_count) {
	float taa_phase = taa_frame_count * 5.588238;
	return fract(52.9829189 * fract(dot(frag_xy + vec2(taa_phase), vec2(0.06711056, 0.00583715))));
}

// Golden-Angle 16-tap unit Vogel disk (64 hardware bilinear depth comparisons, zero grain even without TAA).
const vec2 kAngeVogel16[16] = vec2[16](
		vec2(0.176777, 0.000000),
		vec2(-0.225783, 0.208711),
		vec2(0.034866, -0.393741),
		vec2(0.294031, 0.371722),
		vec2(-0.525378, -0.075402),
		vec2(0.415596, -0.400692),
		vec2(-0.032347, 0.636502),
		vec2(-0.489992, -0.491527),
		vec2(0.727894, 0.126121),
		vec2(-0.541868, 0.571259),
		vec2(0.042702, -0.827420),
		vec2(0.657027, 0.549968),
		vec2(-0.885652, 0.068081),
		vec2(0.577892, -0.715593),
		vec2(0.104540, 0.946233),
		vec2(-0.768104, -0.606438));

// Removing unreachable matrices must not change how the second cascade is filtered.
#ifdef TILE_PASS_DIR
bool ange_uses_short_shadow_atlas() {
	return sc_at_most_two_shadow_cascades() || (tile_view_features & TILE_DIR_SHORT_ATLAS) != 0u;
}
#else
#define ange_uses_short_shadow_atlas sc_at_most_two_shadow_cascades
#endif

float ange_sample_directional_pcss(
		texture2D shadow_tex,
		vec3 coord,
		vec2 uv_scale,
		float z_range,
		vec4 split_offsets,
		float max_split,
		float cone_radius,
		float filter_scale,
		float taa_frame_count, inout vec2 pcss_cs, inout bool have_pcss_cs,
		uvec2 atlas_tile, uint cascade) {
	vec2 pos = coord.xy;
	float depth = coord.z;
	vec2 px_size = scene_data_block.data.directional_shadow_pixel_size;

	// Exact cascade tile UV clamp to prevent blocker/PCF taps from bleeding into neighboring splits.
	// Use max_split (-fade_to == shadow_split_offsets[limit]) rather than split_offsets.w,
	// because unused cascade slots are zeroed for 1- and 2-split directional lights.
	vec2 tile_min = vec2(0.0);
	vec2 tile_max = vec2(1.0);
	bool four_cascades = !ange_uses_short_shadow_atlas() && split_offsets.y > split_offsets.x + 1e-3 && split_offsets.y < max_split - 1e-3;
	bool sdsm = four_cascades && ange_sdsm_active();
	if (sdsm) {
		// Packed pixel rectangles stay exact when multiple suns share one atlas.
		vec2 origin = vec2(atlas_tile.x & 65535u, atlas_tile.x >> 16u);
		vec2 size = vec2(atlas_tile.y & 65535u, atlas_tile.y >> 16u);
		tile_min = (origin + vec2(cascade & 1u, cascade >> 1u) * size) * px_size;
		tile_max = tile_min + size * px_size;
	} else if (split_offsets.x < max_split - 1e-3) {
		if (pos.y < 0.5) {
			tile_max.y = 0.5;
		} else {
			tile_min.y = 0.5;
		}
		if (four_cascades) {
			if (pos.x < 0.5) {
				tile_max.x = 0.5;
			} else {
				tile_min.x = 0.5;
			}
		}
	}
	tile_min += px_size * 0.75;
	tile_max -= px_size * 0.75;

	// The view specialization removes the blocker search from hard-shadow pipelines.
	vec2 uv = clamp(pos, tile_min, tile_max);
	// Far cascades (Cascade 2/3) cover large world texels where multi-tap PCSS/PCF adds
	// heavy TMU traffic with negligible penumbra gain; downgrade to 1-tap HW 2x2 bilinear compare.
	if (cascade >= 2u) {
		return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(uv, depth), 0.0);
	}
	bool hard = !sc_use_directional_soft_shadows() || cone_radius <= 0.0;
	if (hard && (sc_directional_soft_shadow_samples() == 0u || filter_scale <= 1e-4)) {
		return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(uv, depth), 0.0);
	}

	const float search_limit_px = 7.4;
	const float filter_limit_px = 5.4;
	float depth_eps = depth + 1e-5;
	// Clamping both endpoints cannot increase a tap's distance from uv.
	// The adjacent 8x8 tiles cover nearest blockers (7.4 px), bilinear PCSS
	// (5.4 + 0.5 px) and PCF (1 px, or 2 along the SDSM tangent, plus 0.5).
	// Mixed views can reuse PCSS bounds for hard lights. Hard-only views skip both passes.
	if (sc_use_directional_soft_shadows() && depth >= 0.0 && depth <= 1.0 && z_range >= 0.0) {
		ivec2 tile = ivec2(uv * ange_unified.shadow_dimensions.xy) >> 3;
		ivec2 last = ivec2(ange_unified.shadow_dimensions.zw);
		vec2 bounds = texelFetch(sampler2D(directional_shadow_tiles, SAMPLER_NEAREST_CLAMP), clamp(tile, ivec2(0), last), 0).rg;
		// Reversed Z: uniform GREATER results also survive PCF mixing and smoothstep.
		if (depth > bounds.y + 1e-5) {
			return 1.0;
		}
		if (bounds.x > depth_eps) {
			return 0.0;
		}
	}

	if (hard) {
		// Integrate [wing, 1, wing] along each atlas axis. Group adjacent weights
		// into bilinear comparisons so both sides of an edge get the same filter.
		float wing = sdsm ? 1.0 : min(0.125 * filter_scale, 0.5);
		vec2 grid = uv / px_size - 0.5;
		vec2 phase = fract(grid);
		vec2 origin = (floor(grid) + 0.5) * px_size;
		vec2 right_weight = wing + phase;
		vec2 lo = clamp(origin - wing * (1.0 - phase) / (wing + (1.0 - phase)) * px_size, tile_min, tile_max);
		vec2 hi = clamp(origin + (1.0 + wing * phase / right_weight) * px_size, tile_min, tile_max);
		right_weight /= 1.0 + 2.0 * wing;
		vec4 taps = vec4(textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(lo, depth), 0.0),
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(hi.x, lo.y, depth), 0.0),
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(lo.x, hi.y, depth), 0.0),
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(hi, depth), 0.0));
		float coverage = mix(mix(taps.x, taps.y, right_weight.x), mix(taps.z, taps.w, right_weight.x), right_weight.y);
		if (sdsm) {
			// Fit the tangent from the four integrated quadrant comparisons. Extra
			// samples follow the silhouette; its cross-edge footprint stays narrow.
			vec2 gradient = vec2(mix(taps.y - taps.x, taps.w - taps.z, right_weight.y),
					mix(taps.z - taps.x, taps.w - taps.y, right_weight.x));
			float gradient_sq = dot(gradient, gradient);
			if (gradient_sq > 0.12 && coverage > 0.08 && coverage < 0.92) {
				vec2 tangent = vec2(-gradient.y, gradient.x) * inversesqrt(gradient_sq);
				vec2 offset = 2.0 * tangent * px_size;
				float a = textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(uv - offset, tile_min, tile_max), depth), 0.0);
				float b = textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(uv + offset, tile_min, tile_max), depth), 0.0);
				float strength = 0.35 * smoothstep(0.12, 0.35, gradient_sq) * smoothstep(0.08, 0.22, min(coverage, 1.0 - coverage));
				coverage = mix(coverage, 0.5 * (a + b), strength);
			}
			return smoothstep(0.12, 0.88, coverage);
		}
		return coverage;
	}

	if (!have_pcss_cs) {
		float ang = (ange_shadow_ign(gl_FragCoord.xy, taa_frame_count) - 0.5) * 0.5235988;
		// ang in [-pi/12, +pi/12]: degree-4/5 Taylor matches cos/sin to <4.5e-7 / <1.7e-8 without SFU trig.
		float a2 = ang * ang;
		pcss_cs = vec2(
				fma(a2, fma(a2, 1.0 / 24.0, -0.5), 1.0),
				ang * fma(a2, fma(a2, 1.0 / 120.0, -1.0 / 6.0), 1.0));
		have_pcss_cs = true;
	}
	float ca = pcss_cs.x;
	float sa = pcss_cs.y;
	mat2 rot = mat2(vec2(ca, -sa), vec2(sa, ca));

	// Mid cascade (Cascade 1) skips the 13-tap blocker search + 16-tap Vogel PCSS loop:
	// low/medium 2-split uses 1-tap HW bilinear compare; high/ultra uses a single 4-tap rotated PCF batch.
	if (cascade == 1u) {
		if (sc_at_most_two_shadow_cascades() && sc_directional_soft_shadow_samples() <= 4u) {
			return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(uv, depth), 0.0);
		}
		vec2 r_uv = px_size * clamp(filter_scale * 0.9, 0.5, 1.5);
		vec2 o0 = rot[0] * r_uv;
		vec2 o1 = rot[1] * r_uv;
		return dot(vec4(
						   textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + o0, tile_min, tile_max), depth), 0.0),
						   textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos - o0, tile_min, tile_max), depth), 0.0),
						   textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + o1, tile_min, tile_max), depth), 0.0),
						   textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos - o1, tile_min, tile_max), depth), 0.0)),
				vec4(0.25));
	}

	// uv_scale converts meters to atlas UV, including the cascade tile scale.
	// Limit the angular search footprint to the existing mobile sampling budget.
	vec2 search_uv = min(abs(uv_scale) * max(z_range, 0.0) * cone_radius, px_size * search_limit_px);
	vec2 sr0 = rot[0] * search_uv;
	vec2 sr1 = rot[1] * search_uv;
#ifdef ANGE_TILE_LIGHTING_PASS
	if ((tile_view_features & TILE_DIR_SHADOW_MINMAX) != 0u) {
		// Bound all blocker taps and the largest possible rotated PCF disk.
		// Every absolute Vogel component is <= 0.946233 and blocker depth is <= 1.
		vec2 blk_half = max(max(abs(sr0), abs(sr1)), (abs(sr0) + abs(sr1)) * 0.707107) + px_size * 0.01;
		vec2 max_pcf_uv = min(abs(uv_scale) * (max(1.0 - depth, 0.0) * max(z_range, 0.0) * cone_radius), px_size * filter_limit_px);
		vec2 pcf_half = (abs(rot[0] * max_pcf_uv) + abs(rot[1] * max_pcf_uv)) * 0.96 + px_size;
		vec2 ext = max(blk_half, pcf_half);
		vec2 lo_uv = clamp(pos - ext, tile_min, tile_max);
		vec2 hi_uv = clamp(pos + ext, tile_min, tile_max);
		// The sampler selects bilinear neighbors *after* the cascade clamp.
		ivec2 atlas_sz = textureSize(sampler2D(directional_shadow_minmax, SAMPLER_NEAREST_CLAMP), 0) * 4;
		ivec2 lo_tx = clamp(ivec2(floor(lo_uv * vec2(atlas_sz))) - 1, ivec2(0), atlas_sz - 1);
		ivec2 hi_tx = clamp(ivec2(floor(hi_uv * vec2(atlas_sz))) + 1, ivec2(0), atlas_sz - 1);
		int mip = 0;
		ivec2 lo_c = lo_tx >> 2;
		ivec2 hi_c = hi_tx >> 2;
		while (mip < 3 && any(greaterThan(hi_c - lo_c, ivec2(1)))) {
			lo_c >>= 1;
			hi_c >>= 1;
			mip++;
		}
		if (all(lessThanEqual(hi_c - lo_c, ivec2(1)))) {
			vec2 mm00 = texelFetch(sampler2D(directional_shadow_minmax, SAMPLER_NEAREST_CLAMP), lo_c, mip).rg;
			vec2 mm10 = texelFetch(sampler2D(directional_shadow_minmax, SAMPLER_NEAREST_CLAMP), ivec2(hi_c.x, lo_c.y), mip).rg;
			vec2 mm01 = texelFetch(sampler2D(directional_shadow_minmax, SAMPLER_NEAREST_CLAMP), ivec2(lo_c.x, hi_c.y), mip).rg;
			vec2 mm11 = texelFetch(sampler2D(directional_shadow_minmax, SAMPLER_NEAREST_CLAMP), hi_c, mip).rg;
			float win_min = min(min(mm00.x, mm10.x), min(mm01.x, mm11.x));
			float win_max = max(max(mm00.y, mm10.y), max(mm01.y, mm11.y));
			if (win_max <= depth_eps) {
				return 1.0;
			}
			// All 13 taps block and every GREATER comparison fails.
			if (win_min > depth_eps) {
				return 0.0;
			}
		}
	}
#endif

	// 13-tap blocker search issued in 4-wide texture batches (center + 3x4) with branchless masking
	// for 4x Texture-Pipe ILP on Mali Valhall / Adreno while remaining bit-exact to scalar comparisons.
	vec2 b_in0 = sr0 * 0.42;
	vec2 b_in1 = sr1 * 0.42;
	vec2 b_diag0 = (sr0 + sr1) * 0.707107;
	vec2 b_diag1 = (sr1 - sr0) * 0.707107;

	float dc = textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos, tile_min, tile_max), 0.0).r;
	float mc = float(dc > depth_eps);
	float blocker_sum = dc * mc;
	float blocker_cnt = mc;

	vec4 d_in = vec4(
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + b_in0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + b_in1, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - b_in0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - b_in1, tile_min, tile_max), 0.0).r);
	vec4 m_in = vec4(greaterThan(d_in, vec4(depth_eps)));
	blocker_sum += dot(d_in, m_in);
	blocker_cnt += dot(m_in, vec4(1.0));

	vec4 d_out0 = vec4(
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + sr0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + b_diag0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + sr1, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos + b_diag1, tile_min, tile_max), 0.0).r);
	vec4 m_out0 = vec4(greaterThan(d_out0, vec4(depth_eps)));
	blocker_sum += dot(d_out0, m_out0);
	blocker_cnt += dot(m_out0, vec4(1.0));

	vec4 d_out1 = vec4(
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - sr0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - b_diag0, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - sr1, tile_min, tile_max), 0.0).r,
			textureLod(sampler2D(shadow_tex, SAMPLER_NEAREST_CLAMP), clamp(pos - b_diag1, tile_min, tile_max), 0.0).r);
	vec4 m_out1 = vec4(greaterThan(d_out1, vec4(depth_eps)));
	blocker_sum += dot(d_out1, m_out1);
	blocker_cnt += dot(m_out1, vec4(1.0));

	// Fully lit samples skip the filter.
	if (blocker_cnt <= 0.0) {
		return 1.0;
	}

	float blocker_distance = max(blocker_sum / blocker_cnt - depth, 0.0) * z_range;
	vec2 radius_uv = min(abs(uv_scale) * (blocker_distance * cone_radius), px_size * filter_limit_px);
	// Sub-texel penumbra fast-path: when the entire Vogel disk lies strictly inside a single
	// bilinear cell and radius <= 0.025 texels, a single hardware 2x2 PCF comparison is lossless.
	if (all(lessThanEqual(radius_uv, px_size * 0.025))) {
		vec2 inv_px = 1.0 / px_size;
		vec2 lo_cell = floor((pos - radius_uv) * inv_px - 0.5);
		vec2 hi_cell = floor((pos + radius_uv) * inv_px - 0.5);
		if (lo_cell == hi_cell) {
			return textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos, tile_min, tile_max), depth), 0.0);
		}
	}
	mat2 pcf_rot = mat2(rot[0] * radius_uv, rot[1] * radius_uv);

#define ANGE_VOGEL_BATCH4(m_i0, m_i1, m_i2, m_i3)                                                                                                          \
	dot(vec4(                                                                                                                                              \
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + pcf_rot * kAngeVogel16[m_i0], tile_min, tile_max), depth), 0.0),  \
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + pcf_rot * kAngeVogel16[m_i1], tile_min, tile_max), depth), 0.0),  \
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + pcf_rot * kAngeVogel16[m_i2], tile_min, tile_max), depth), 0.0),  \
				textureLod(sampler2DShadow(shadow_tex, shadow_sampler), vec3(clamp(pos + pcf_rot * kAngeVogel16[m_i3], tile_min, tile_max), depth), 0.0)), \
			vec4(1.0))

	// Probe the 4 outermost Vogel perimeter taps first (16 bilinear HW compares in 1 parallel 4-tap batch).
	// When all 13 blocker taps AND all 4 perimeter taps are occluded, skip the remaining 12 taps;
	// otherwise finish the remaining 12 taps in 3 parallel 4-tap batches (zero loop/index overhead).
	float sum = ANGE_VOGEL_BATCH4(12, 13, 14, 15);
	if (blocker_cnt >= 13.0 && sum <= 0.0) {
		return 0.0;
	}
	sum += ANGE_VOGEL_BATCH4(0, 1, 2, 3);
	sum += ANGE_VOGEL_BATCH4(4, 5, 6, 7);
	sum += ANGE_VOGEL_BATCH4(8, 9, 10, 11);
#undef ANGE_VOGEL_BATCH4
	return sum * (1.0 / 16.0);
}

float ange_eval_directional_pssm_shadow(uint i, vec3 vertex, vec3 bias_normal, float taa_frame_count) {
	float depth_z = -vertex.z;
	float max_split = -directional_lights.data[i].fade_to;
	if (depth_z >= max_split) {
		return 1.0;
	}

	vec3 light_dir = directional_lights.data[i].direction;
	vec3 base_normal_bias = bias_normal * (1.0 - max(0.0, dot(light_dir, -bias_normal)));
	base_normal_bias -= light_dir * dot(light_dir, base_normal_bias);

#define ANGE_PSSM_BIAS(m_var, m_idx)                                                           \
	{                                                                                          \
		m_var.xyz += base_normal_bias * directional_lights.data[i].shadow_normal_bias[m_idx] + \
				light_dir * directional_lights.data[i].shadow_bias[m_idx];                     \
	}

	// Directional shadow matrices are strictly orthographic (row 3 == (0,0,0,1)), so w == 1.0.
	vec4 split_offsets = directional_lights.data[i].shadow_split_offsets;
	vec3 pssm_coord;
	vec2 cascade_uv_scale;
	float cascade_z_range;
	float split_end;
	uint cascade;
	if (depth_z < split_offsets.x) {
		vec4 v = vec4(vertex, 1.0);
		ANGE_PSSM_BIAS(v, 0)
		pssm_coord = (directional_lights.data[i].shadow_matrix1 * v).xyz;
		cascade_uv_scale = directional_lights.data[i].uv_scale1;
		cascade_z_range = directional_lights.data[i].shadow_z_range.x;
		split_end = split_offsets.x;
		cascade = 0u;
	} else if (ange_uses_short_shadow_atlas() || depth_z < split_offsets.y) {
		vec4 v = vec4(vertex, 1.0);
		ANGE_PSSM_BIAS(v, 1)
		pssm_coord = (directional_lights.data[i].shadow_matrix2 * v).xyz;
		cascade_uv_scale = directional_lights.data[i].uv_scale2;
		cascade_z_range = directional_lights.data[i].shadow_z_range.y;
		split_end = split_offsets.y;
		cascade = 1u;
	} else if (depth_z < split_offsets.z) {
		vec4 v = vec4(vertex, 1.0);
		ANGE_PSSM_BIAS(v, 2)
		pssm_coord = (directional_lights.data[i].shadow_matrix3 * v).xyz;
		cascade_uv_scale = directional_lights.data[i].uv_scale3;
		cascade_z_range = directional_lights.data[i].shadow_z_range.z;
		split_end = split_offsets.z;
		cascade = 2u;
	} else {
		vec4 v = vec4(vertex, 1.0);
		ANGE_PSSM_BIAS(v, 3)
		pssm_coord = (directional_lights.data[i].shadow_matrix4 * v).xyz;
		cascade_uv_scale = directional_lights.data[i].uv_scale4;
		cascade_z_range = directional_lights.data[i].shadow_z_range.w;
		split_end = split_offsets.w;
		cascade = 3u;
	}

	// The light buffer stores tan(angular diameter). Filter in terms of emitter radius.
	// At the 90-degree endpoint, tan(pi/2) can round to either sign.
	float soft_scale = directional_lights.data[i].soft_shadow_scale;
	float cone_radius = 0.0;
	vec2 pcss_cs = vec2(1.0, 0.0);
	bool have_pcss_cs = false;
	if (sc_use_directional_soft_shadows()) {
		if (i < 8u) {
			cone_radius = ange_unified.dir_soft_cone_radius[i >> 2u][i & 3u];
		} else {
			float diameter = abs(directional_lights.data[i].softshadow_angle);
			if (diameter > 0.0) {
				cone_radius = diameter / (1.0 + sqrt(1.0 + diameter * diameter)) * soft_scale;
			}
		}
	}

	// Share a single inlined call site for primary and cascade-blend PCSS evaluation
	// to halve shadow shader code size and Mali Valhall register allocation.
	// max_split (-fade_to == shadow_split_offsets[limit]) marks the last physical map across 1-, 2-, and 4-cascade atlases.
	float shadow = 1.0;
	vec3 cur_coord = pssm_coord;
	vec2 cur_uv_scale = cascade_uv_scale;
	float cur_z_range = cascade_z_range;
	uint cur_cascade = cascade;
	bool need_blend = sc_directional_light_blend_split(i) && split_end < max_split && depth_z > 0.9 * split_end;
#ifdef GL_EXT_control_flow_attributes
	[[dont_unroll]]
#endif
	for (int pass = 0; pass < 2; pass++) {
		float s = ange_sample_directional_pcss(
				directional_shadow_atlas,
				cur_coord,
				cur_uv_scale,
				cur_z_range,
				split_offsets,
				max_split,
				cone_radius,
				soft_scale,
				taa_frame_count, pcss_cs, have_pcss_cs, directional_lights.data[i].atlas_tile, cur_cascade);
		if (pass == 0) {
			shadow = s;
			if (!need_blend) {
				break;
			}
			vec4 v = vec4(vertex, 1.0);
			if (ange_uses_short_shadow_atlas() || cascade == 0u) {
				ANGE_PSSM_BIAS(v, 1)
				cur_coord = (directional_lights.data[i].shadow_matrix2 * v).xyz;
				cur_uv_scale = directional_lights.data[i].uv_scale2;
				cur_z_range = directional_lights.data[i].shadow_z_range.y;
			} else if (cascade == 1u) {
				ANGE_PSSM_BIAS(v, 2)
				cur_coord = (directional_lights.data[i].shadow_matrix3 * v).xyz;
				cur_uv_scale = directional_lights.data[i].uv_scale3;
				cur_z_range = directional_lights.data[i].shadow_z_range.z;
			} else {
				ANGE_PSSM_BIAS(v, 3)
				cur_coord = (directional_lights.data[i].shadow_matrix4 * v).xyz;
				cur_uv_scale = directional_lights.data[i].uv_scale4;
				cur_z_range = directional_lights.data[i].shadow_z_range.w;
			}
			cur_cascade = cascade + 1u;
		} else {
			shadow = mix(shadow, s, smoothstep(0.9 * split_end, split_end, depth_z));
		}
	}

#undef ANGE_PSSM_BIAS
#ifndef TILE_PASS_DIR
#undef ange_uses_short_shadow_atlas
#endif

	// Exact distance fade parity with RenderForwardMobile (smoothstep on negative view-space vertex.z):
	shadow = mix(shadow, 1.0, smoothstep(directional_lights.data[i].fade_from, directional_lights.data[i].fade_to, vertex.z));
	return shadow;
}

// Subtle grounded analytical shoe/foot ambient contact occlusion for skinned characters.
float ange_eval_capsule_ambient_ao(vec3 world_pos, vec3 world_normal) {
	uint count = min(ange_unified.capsule_and_zbin_counts.x, 16u);
	if (count == 0u) {
		return 1.0;
	}
	float amb_ao = 1.0;
	for (uint i = 0u; i < count; i++) {
		vec4 p0r = ange_unified.capsule_p0_radius[i];
		vec4 p1s = ange_unified.capsule_p1_strength[i];
		vec3 a = p0r.xyz;
		vec3 b = p1s.xyz;
		float rad = max(p0r.w, 0.02);
		float strength = p1s.w;

		vec3 seg = b - a;
		float seg_len2 = max(dot(seg, seg), 1e-5);
		float t_amb = clamp(dot(world_pos - a, seg) / seg_len2, 0.0, 1.0);
		vec3 closest = a + seg * t_amb;
		vec3 to_cap = closest - world_pos;
		float d2 = dot(to_cap, to_cap);
		float max_r = rad * 3.5;
		if (d2 > max_r * max_r || d2 <= 1e-8) {
			continue;
		}
		float inv_dist = inversesqrt(d2);
		float ndotc = clamp(dot(world_normal, to_cap) * inv_dist, 0.0, 1.0);
		float ratio = min(rad * inv_dist, 1.0);
		float cap_ao = 1.0 - strength * 0.38 * ndotc * ratio * ratio * ratio;
		amb_ao = min(amb_ao, clamp(cap_ao, 0.58, 1.0));
	}
	return amb_ao;
}
