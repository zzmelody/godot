/**************************************************************************/
/*  ange_gpu_driver_quirks.h                                              */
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

#include "core/string/print_string.h"
#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"

namespace RendererSceneRenderImplementation {

// Single source of truth for GPU vendor/driver quirks in ange_unified.
// Main rendering orchestration checks semantic capability flags here rather than
// scattering vendor/model string comparisons across render passes.
struct AngeGpuDriverQuirks {
	String api_name;
	String vendor_name;
	String device_name;

	bool is_vulkan = false;
	bool is_metal = false;
	bool is_adreno = false;
	bool is_adreno_730 = false;
	bool is_adreno_740 = false;
	bool is_mali = false;
	bool is_mali_g615 = false;
	bool is_imgtec = false;

	// Semantic capability / workaround flags:
	// Adreno 730/740 qglc SPIR-V size cliff on monolithic lighting uber-shaders.
	bool prefer_compact_tile_variants = false;
	// Keep the generic loop unless the single-light specialization has been
	// verified on this GPU. This path darkens lit surfaces on Adreno 730.
	bool prefer_single_directional_exit = false;
	// Adreno 740 fails to link layout(depth_less) raymarch fragment shaders (VkResult -13).
	bool avoid_frag_depth_less_raymarch = false;
	// Mali-G615 MC6 Vulkan CSF loses queue on 1x/unsupported-2x dense Flora depth targets.
	bool avoid_mali_g615_single_sample_flora = false;
	// Imagination PowerVR Rogue has fragile shader cache mutex/cleanup behavior.
	bool conservative_shader_cache = false;

	// Cross-platform tile-lighting pass granularity:
	// - FINE (Apple Metal, Qualcomm Adreno, PowerVR, Desktop): Indirect + Dir + [SharpRefl] + [Local] + Fog.
	// - MALI_COARSE (ARM Mali Valhall): keeps Base(Indirect+Dir+SharpRefl) fused in 1 fullscreen draw
	//   to avoid Valhall's +1.54ms extra fullscreen draw overhead, while still stripping Local & Fog.
	enum TileSplitPolicy {
		TILE_SPLIT_FINE,
		TILE_SPLIT_MALI_COARSE,
	};

	enum TileFogComposeMode {
		TILE_FOG_INLINE,
		TILE_FOG_DUAL_SRC,
		TILE_FOG_METAL_FBFETCH,
		TILE_FOG_TRANSIENT_SUBPASS,
	};

	TileSplitPolicy tile_split_policy = TILE_SPLIT_FINE;
	bool supports_color_input_self_read = false;
	bool supports_dual_src_tile_fog = false;

	TileFogComposeMode choose_tile_fog_mode(bool p_camera_water) const {
		if (supports_color_input_self_read) {
			return TILE_FOG_METAL_FBFETCH;
		}
		if (supports_dual_src_tile_fog && !p_camera_water) {
			return TILE_FOG_DUAL_SRC;
		}
		return TILE_FOG_TRANSIENT_SUBPASS;
	}

	void detect(RenderingDevice *p_rd) {
		if (!p_rd) {
			return;
		}
		api_name = p_rd->get_device_api_name();
		vendor_name = p_rd->get_device_vendor_name();
		device_name = p_rd->get_device_name();

		is_vulkan = api_name.contains("Vulkan");
		is_metal = api_name.contains("Metal");
		is_adreno = is_vulkan && (vendor_name.contains("Qualcomm") || device_name.contains("Adreno"));
		is_adreno_730 = is_adreno && device_name.contains("730");
		is_adreno_740 = is_adreno && device_name.contains("740");
		is_mali = is_vulkan && (vendor_name.contains("ARM") || device_name.contains("Mali"));
		is_mali_g615 = is_mali && device_name.contains("Mali-G615");
		is_imgtec = is_vulkan && (vendor_name.contains("Imagination") || vendor_name.contains("ImgTec") || device_name.contains("PowerVR"));

		prefer_compact_tile_variants = is_adreno || is_metal || is_imgtec;
		prefer_single_directional_exit = is_adreno_740;
		avoid_frag_depth_less_raymarch = is_adreno_740;
		avoid_mali_g615_single_sample_flora = is_mali_g615;
		conservative_shader_cache = is_imgtec;
		tile_split_policy = is_mali ? TILE_SPLIT_MALI_COARSE : TILE_SPLIT_FINE;
		supports_color_input_self_read = p_rd->has_feature(RenderingDevice::SUPPORTS_COLOR_INPUT_SELF_READ);
		supports_dual_src_tile_fog = p_rd->has_feature(RenderingDevice::SUPPORTS_DUAL_SRC_BLEND) && !is_metal;

		print_line(vformat("[ange_unified] GPU quirks active for %s (%s / %s): split=%s fog_fbfetch=%s fog_dualsrc=%s compact_tile=%s avoid_depth_less=%s mali_g615_flora=%s imgtec=%s",
				device_name, vendor_name, api_name,
				tile_split_policy == TILE_SPLIT_MALI_COARSE ? "mali_coarse" : "fine",
				supports_color_input_self_read ? "true" : "false",
				supports_dual_src_tile_fog ? "true" : "false",
				prefer_compact_tile_variants ? "true" : "false",
				avoid_frag_depth_less_raymarch ? "true" : "false",
				avoid_mali_g615_single_sample_flora ? "true" : "false",
				conservative_shader_cache ? "true" : "false"));
	}
};

} // namespace RendererSceneRenderImplementation
