// Signed distances at the four physical near-plane corners, in viewport order.
float camera_water_distance(vec4 corners, vec2 uv) {
	return mix(mix(corners.x, corners.y, uv.x), mix(corners.z, corners.w, uv.x), uv.y);
}
float wave_water_distance_eval(vec4 corners, vec2 uv, float time, float profile_delta, float valid) {
	float d = camera_water_distance(corners, uv);
	if (valid < 0.5) {
		return d;
	}
	d += profile_delta;
	return d + .002 * sin(uv.x * 37.0 + time * 3.2) * (1.0 - smoothstep(.0, .016, abs(d)));
}
// Read the 2 adjacent samples directly from the UBO profile array without copying vec4[8] (128B) to thread stack.
#define WAVE_WATER_PROFILE_DELTA(profile_arr, uv_x)                                                                                         \
	mix(                                                                                                                                    \
			(profile_arr)[min(int(clamp((uv_x), 0.0, 1.0) * 31.0), 30) >> 2][min(int(clamp((uv_x), 0.0, 1.0) * 31.0), 30) & 3],             \
			(profile_arr)[(min(int(clamp((uv_x), 0.0, 1.0) * 31.0), 30) + 1) >> 2][(min(int(clamp((uv_x), 0.0, 1.0) * 31.0), 30) + 1) & 3], \
			clamp((uv_x), 0.0, 1.0) * 31.0 - float(min(int(clamp((uv_x), 0.0, 1.0) * 31.0), 30)))
#define WAVE_WATER_DISTANCE(corners, uv, time, profile_arr, valid) \
	wave_water_distance_eval((corners), (uv), (time), ((valid) < 0.5 ? 0.0 : WAVE_WATER_PROFILE_DELTA((profile_arr), (uv).x)), (valid))
float wave_water_distance(vec4 corners, vec2 uv, float time, vec4 profile[8], float valid) {
	float d = camera_water_distance(corners, uv);
	if (valid < 0.5) {
		return d;
	}
	float x = clamp(uv.x, 0., 1.) * 31.;
	int a = min(int(x), 30), b = a + 1;
	d += mix(profile[a >> 2][a & 3], profile[b >> 2][b & 3], x - float(a));
	return d + .002 * sin(uv.x * 37.0 + time * 3.2) * (1.0 - smoothstep(.0, .016, abs(d)));
}

// Draw-call uniform conservative [d_lo, d_hi] across the entire viewport.
vec2 water_view_distance_bounds(vec4 corners, vec4 profile[8], float valid) {
	float c_min = min(min(corners.x, corners.y), min(corners.z, corners.w));
	float c_max = max(max(corners.x, corners.y), max(corners.z, corners.w));
	if (valid < 0.5) {
		return vec2(c_min, c_max);
	}
	vec4 p_lo4 = min(min(min(profile[0], profile[1]), min(profile[2], profile[3])),
			min(min(profile[4], profile[5]), min(profile[6], profile[7])));
	vec4 p_hi4 = max(max(max(profile[0], profile[1]), max(profile[2], profile[3])),
			max(max(profile[4], profile[5]), max(profile[6], profile[7])));
	float p_min = min(min(p_lo4.x, p_lo4.y), min(p_lo4.z, p_lo4.w));
	float p_max = max(max(p_hi4.x, p_hi4.y), max(p_hi4.z, p_hi4.w));
	return vec2(c_min + p_min - 0.005, c_max + p_max + 0.005);
}

bool water_lens_needed_bounds(vec2 b, float fade) {
	if (fade > 0.0) {
		return true;
	}
	float margin = max(0.05, 0.25 * (b.y - b.x));
	return b.y >= -margin && b.x <= margin;
}

bool water_lens_needed(vec4 corners, vec4 profile[8], float valid, float fade) {
	if (fade > 0.0) {
		return true;
	}
	return water_lens_needed_bounds(water_view_distance_bounds(corners, profile, valid), fade);
}

bool water_view_fully_submerged_bounds(vec2 b) {
	float margin = max(0.05, 0.25 * (b.y - b.x));
	return b.y < -margin;
}

bool water_view_fully_submerged(vec4 corners, vec4 profile[8], float valid) {
	return water_view_fully_submerged_bounds(water_view_distance_bounds(corners, profile, valid));
}

#ifndef WATER_RAY_COMPUTE
// Bilateral reconstruction in screen XY and distance to the water/air interface.
// Interpolate the cumulative integral in meters, truncated by this fragment's depth.
vec3 water_path_light(texture2DArray volume, ivec2 size, vec2 uv, float path, float exit_depth) {
	float q = sqrt(clamp(path / max(exit_depth, .001), 0., 1.)) * 4.;
	int k = min(int(q), 3);
	// Smooth underwater interior fast path: when all 4 quarter-res taps are wet and agree
	// with exit_depth within 5% of the bilateral range (weight >= 0.9975), hardware bilinear
	// matches the 4-tap bilateral sum while replacing 8 texelFetches with 1 gather + 1-2 textureLods.
	vec4 ga = textureGather(sampler2DArray(volume, SAMPLER_LINEAR_CLAMP), vec3(uv, float(k)), 3);
	float range_tol = 0.05 * (0.12 + 0.06 * exit_depth);
	if (all(greaterThan(ga, vec4(0.0))) && all(lessThan(abs(ga - exit_depth), vec4(range_tol)))) {
		vec3 hi_rgb = textureLod(sampler2DArray(volume, SAMPLER_LINEAR_CLAMP), vec3(uv, float(k)), 0.0).rgb;
		vec3 lo_rgb = (k == 0) ? vec3(0.0) : textureLod(sampler2DArray(volume, SAMPLER_LINEAR_CLAMP), vec3(uv, float(k - 1)), 0.0).rgb;
		float fraction = (16.0 * path / max(exit_depth, 0.001) - float(k * k)) / float(2 * k + 1);
		return mix(lo_rgb, hi_rgb, clamp(fraction, 0.0, 1.0));
	}
	vec2 pixel = uv * vec2(size) - .5;
	vec2 f = fract(pixel);
	vec3 sum = vec3(0);
	float weight = 0.;
	for (int i = 0; i < 4; ++i) {
		ivec2 offset = ivec2(i & 1, i >> 1);
		ivec2 tap = clamp(ivec2(floor(pixel)) + offset, ivec2(0), size - 1);
		vec4 hi = texelFetch(sampler2DArray(volume, SAMPLER_LINEAR_CLAMP), ivec3(tap, k), 0);
		if (hi.a <= 0.) {
			continue;
		}
		vec3 lo = k == 0 ? vec3(0) : texelFetch(sampler2DArray(volume, SAMPLER_LINEAR_CLAMP), ivec3(tap, k - 1), 0).rgb;
		vec2 spatial = mix(1. - f, f, vec2(offset));
		float delta = (hi.a - exit_depth) / (.12 + .06 * exit_depth);
		float w = spatial.x * spatial.y / (1. + delta * delta);
		float fraction = (16. * path / hi.a - float(k * k)) / float(2 * k + 1);
		sum += mix(lo, hi.rgb, clamp(fraction, 0., 1.)) * w;
		weight += w;
	}
	return sum / max(weight, .0001);
}

// A local first-order refractive offset keeps opaque samples on tile. Evaluate
// derivatives before any per-pixel mask, including the dry side of the waterline.
vec3 water_lens(vec3 color, vec2 uv, float d, float fade) {
	vec3 dx = dFdx(color), dy = dFdy(color);
	float width = max(.00001, 4.5 * fwidth(d));
	if (fade > 0.) {
		vec2 grid = uv * vec2(22., 13.);
		vec2 cell = floor(grid);
		float seed = fract(52.982 * fract(dot(cell, vec2(.06711056, .00583715))));
		vec2 p = fract(grid) - vec2(.25 + .5 * seed, .23 + .54 * (1. - fade) * fract(seed * 19.));
		p.y *= .74;
		float r = length(p) / (.052 + .11 * fract(seed * 7.));
		float edge = smoothstep(.19, .47, max(abs(uv.x - .5), abs(uv.y - .5)));
		float film = fade * edge * step(.64, seed) * (1. - smoothstep(.76, 1., r));
		vec3 displaced = clamp((dx * p.x + dy * p.y) * 6., -color * .45, color * .45);
		return max(vec3(0), color + film * (displaced + vec3(.49, .58, .61) * smoothstep(.35, .8, r) * smoothstep(.0, .055, -p.y)));
	}
	float q = d / width;
	float band = 1. - smoothstep(.58, 1., abs(q));
	float bevel = smoothstep(.08, .49, q) * (1. - smoothstep(.49, .91, q));
	float tir = 1. - smoothstep(.08, .71, abs(q + .17));
	vec3 bend = clamp(dy * vec3(2.5, 2.22, 1.98) * clamp(2. * q, -1., 1.), -color * .44, color * .44);
	return max(vec3(0), (color + band * bend) * (1. - .62 * tir) + bevel * vec3(.31, .38, .43));
}
float camera_water_coverage(float distance_m) {
	float width = max(fwidth(distance_m), .0001);
	return 1. - smoothstep(-width * .5, width * .5, distance_m);
}
// Effective path for scene contrast. Preserve the first half meter and
// reach 10.8 optical meters at 4 m for the clear ocean material.
float water_optical_path(float path_m) {
	return path_m + 0.40 * smoothstep(0.50, 1.00, path_m) + 6.40 * smoothstep(2.30, 4.00, path_m);
}

vec3 water_scene_transmission(vec3 extinction, float path) {
	return exp(-max(extinction, vec3(0.0)) * water_optical_path(max(path, 0.0)));
}

vec3 camera_water_transport(vec3 color, vec3 extinction, vec3 source, float path) {
	vec3 transmission = water_scene_transmission(extinction, path);
	return mix(source, color, transmission);
}

// Stratified volumetric sun shafts in the illuminated part of the water column.
// Follow the refracted solar ray back to its wave-modulated entry point on the surface
// with forward scattering phase and near-lens attenuation so shafts stay delicate and continuous.
vec3 water_sun_shafts(vec3 start, vec3 ray, float d, float path, vec3 sun, vec3 color,
		vec3 extinction, float time, vec2 controls) {
	if (d >= 0.0 || controls.x <= 0.0 || sun.y <= 0.0 || path <= 0.0) {
		return vec3(0.0);
	}
	vec3 incident = refract(-sun, vec3(0.0, 1.0, 0.0), 1.0 / 1.333);
	float phase = controls.y > 0.5 ? 0.0 : time;
	float cos_theta = clamp(dot(ray, -incident), -1.0, 1.0);
	// Soft Henyey-Greenstein forward scattering lobe toward the refracted sun direction.
	float g = 0.55;
	float hg = (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * cos_theta, 0.08), 1.5);
	float scatter_phase = mix(0.25, 1.0, clamp(hg * 0.35, 0.0, 1.0));
	float max_path = min(18.0, path);
	float step_length = max_path * 0.125;
	vec3 sum = vec3(0.0);
	for (int i = 0; i < 8; ++i) {
		float t = (float(i) + 0.5) * step_length;
		float near_fade = smoothstep(0.9, 3.8, t);
		float sun_path = max(0.0, -(d + t * ray.y)) / max(-incident.y, 0.15);
		vec2 entry = start.xz + ray.xz * t - incident.xz * sun_path;
		float w1 = sin(dot(entry, vec2(1.45, 0.72)) + phase * 0.45);
		float w2 = sin(dot(entry, vec2(-0.63, 1.82)) - phase * 0.33);
		float w3 = sin(dot(entry, vec2(2.75, -2.15)) + phase * 0.62) * 0.45;
		float beam = smoothstep(0.35, 2.05, w1 + w2 + w3);
		sum += (near_fade * beam) * exp(-extinction * (t + sun_path));
	}
	vec3 water_tint = vec3(0.55, 0.88, 0.96);
	return (color * water_tint) * sum * step_length * (0.011 * sun.y * scatter_phase * controls.x);
}
#endif // WATER_RAY_COMPUTE
