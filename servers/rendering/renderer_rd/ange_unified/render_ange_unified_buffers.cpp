/**************************************************************************/
/*  render_ange_unified_buffers.cpp                                       */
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

#include "servers/rendering/renderer_rd/ange_unified/render_ange_unified.h"
#include "servers/rendering/renderer_rd/effects/exposure_histogram.h"
#include "servers/rendering/renderer_rd/effects/separate_translucency.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/ltc_lut.gen.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
#include "modules/texture_streaming/texture_streaming.h"
#endif

using namespace RendererSceneRenderImplementation;

/* RenderBufferDataAngeUnified */

void RenderAngeUnified::RenderBufferDataAngeUnified::free_data() {
	water_budget.detach();
	RD *rd = RD::get_singleton();
	for (RID *id : { &gbuf0, &gbuf1, &gbuf2, &tile_color, &lit_color }) {
		if (id->is_valid()) {
			rd->free_rid(*id);
			*id = RID();
		}
	}
	compact_normal = RID();
	gbuf_depth[0] = RID();
	gbuf_depth[1] = RID();
	last_resolved_color = RID();
	last_resolved_depth = RID();
	screen_history = ScreenGIHistory();
	if (water_reflections.dispatch.is_valid()) {
		rd->free_rid(water_reflections.dispatch);
	}
	water_reflections = WaterReflectionBuffers();
	water_caustics = WaterCausticsCache();
	clear_cached_handles();
	allocated_size = Size2i();
	allocated_views = 0;
	depth_ping_index = 0;
	prev_frame_valid = false;
	velocity_static_cleared = false;
	cleared_reactive_mask = RID();
	half_res_alpha_used_this_frame = false;
	half_res_alpha_idle_frames = 0;
	if (sdsm.buffer.is_valid()) {
		rd->free_rid(sdsm.buffer);
	}
	const uint64_t next_generation = sdsm.generation + 1;
	sdsm = ShadowDistribution();
	sdsm.generation = next_generation;
	if (render_buffers) {
		fog_history = {};
		render_buffers->clear_context(SNAME("near_volumetric"));
		render_buffers->clear_context(SNAME("ultra_water"));
		render_buffers->clear_context(SNAME("screen_cloud"));
		cloud_history = {};
		render_buffers->clear_context(SNAME("half_res_local_fog"));
		local_history = {};
		render_buffers->clear_context(SNAME("world_shafts"));
		shaft_history = {};
		render_buffers->clear_context(RB_SCOPE_ANGE_UNIFIED);
		render_buffers->clear_context(SNAME("compact_geometry"));
		render_buffers->clear_context(SNAME("ange_taau"));
		render_buffers->clear_context(SNAME("ange_unified_gi"));
		render_buffers->clear_context(SNAME("ange_unified_gbuf"));
		render_buffers->clear_context(SNAME("ange_water_refraction"));
	}
}

void RenderAngeUnified::RenderBufferDataAngeUnified::configure(RenderSceneBuffersRD *p_render_buffers) {
	if (render_buffers) {
		free_data();
	}
	render_buffers = p_render_buffers;
	depth_ping_index = 0;
}

void RenderAngeUnified::RenderBufferDataAngeUnified::ensure_allocated(RD::DataFormat p_color_format) {
	ERR_FAIL_NULL(render_buffers);
	const Size2i sz = render_buffers->get_internal_size();
	const uint32_t views = render_buffers->get_view_count();
	if (gbuf0.is_valid() && allocated_size == sz && allocated_color_format == p_color_format && allocated_views == views) {
		return;
	}

	RD *rd = RD::get_singleton();
	for (RID *id : { &gbuf0, &gbuf1, &gbuf2, &tile_color, &lit_color }) {
		if (id->is_valid()) {
			rd->free_rid(*id);
			*id = RID();
		}
	}
	gbuf_depth[0] = RID();
	gbuf_depth[1] = RID();

	// A storage-capable flora pass can change the native attachment format.
	render_buffers->clear_context(SNAME("ange_unified_gbuf"));
	render_buffers->clear_context(SNAME("ange_water_refraction"));

	render_buffers->clear_context(SNAME("compact_geometry"));
	compact_normal = RID();
	gbuf0_wide = false;

	// Keep SAMPLING_BIT off GBuf0/1/2 so Metal promotes them to MTL::StorageModeMemoryless
	// and fuses all 5 TBDR subpasses inside a single hardware RenderCommandEncoder!
	const uint32_t gbuf_transient_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_TRANSIENT_BIT;
	const uint32_t gbuf_depth_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;

	auto make_tex = [&](RD::DataFormat p_fmt, uint32_t p_usage) -> RID {
		RD::TextureFormat tf;
		tf.format = p_fmt;
		tf.width = MAX(1, sz.x);
		tf.height = MAX(1, sz.y);
		tf.mipmaps = 1;
		tf.usage_bits = p_usage;
		// The G-buffer inputs expire with this render pass. Depth history and scene color survive it.
		tf.is_discardable = (p_usage & RD::TEXTURE_USAGE_TRANSIENT_BIT) != 0;
		if (views > 1) {
			tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
			tf.array_layers = views;
		}
		return rd->texture_create(tf, RD::TextureView());
	};

	gbuf0 = make_tex(RD::DATA_FORMAT_R8G8B8A8_UNORM, gbuf_transient_usage);
	gbuf1 = make_tex(RD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32, gbuf_transient_usage);
	gbuf2 = make_tex(RD::DATA_FORMAT_R8G8B8A8_UNORM, gbuf_transient_usage);
	depth_ping_index = 0;
	if (SceneShaderAngeUnified::use_hw_depth_input()) {
		if (render_buffers->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED && render_buffers->has_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH)) {
			const RID depth = render_buffers->get_depth_texture();
			RD::TextureFormat format = rd->texture_get_format(depth);
			format.is_discardable = true;
			const RID alt = render_buffers->create_texture_from_format(RB_SCOPE_ANGE_UNIFIED, SNAME("depth_ping_alt"), format);
			// Store the initial far depth even if the first history sample is in a later frame.
			for (RID target : { depth, alt }) {
				RID clear_fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(views, target);
				rd->texture_set_discardable(target, false);
				rd->draw_list_begin(clear_fb, RD::DRAW_CLEAR_DEPTH, Vector<Color>(), 0.0f);
				rd->draw_list_end();
				rd->texture_set_discardable(target, true);
			}
		}
	} else {
		for (int i = 0; i < 2; i++) {
			RID target = render_buffers->create_texture(SNAME("ange_unified_gbuf"), i ? SNAME("history_1") : SNAME("history_0"), RD::DATA_FORMAT_R32_SFLOAT, gbuf_depth_usage);
			gbuf_depth[i] = target;
			RID clear_fb = FramebufferCacheRD::get_singleton()->get_cache(target);
			rd->draw_list_begin(clear_fb, RD::DRAW_CLEAR_COLOR_0, { Color(0, 0, 0, 0) });
			rd->draw_list_end();
		}
	}

	allocated_size = sz;
	allocated_color_format = p_color_format;
	allocated_views = views;
	curr_depth_ping = 0;
	last_valid_depth_ping = 0;
	prev_frame_valid = false;
	velocity_static_cleared = false;
	cleared_reactive_mask = RID();
	clear_cached_handles();
}

void RenderAngeUnified::RenderBufferDataAngeUnified::sync_depth_ping(uint32_t p_ping) {
	if (depth_ping_index != (p_ping & 1u) && render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, SNAME("depth_ping_alt"))) {
		render_buffers->swap_named_textures(RB_SCOPE_BUFFERS, RB_TEX_DEPTH, RB_SCOPE_ANGE_UNIFIED, SNAME("depth_ping_alt"));
		depth_ping_index = p_ping & 1u;
	}
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_depth_ping(uint32_t p_ping) const {
	if (!SceneShaderAngeUnified::use_hw_depth_input()) {
		return gbuf_depth[p_ping & 1u];
	}
	if (!render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, SNAME("depth_ping_alt"))) {
		return RID();
	}
	return (p_ping & 1u) == depth_ping_index ? render_buffers->get_depth_texture() : render_buffers->get_texture(RB_SCOPE_ANGE_UNIFIED, SNAME("depth_ping_alt"));
}

void RenderAngeUnified::RenderBufferDataAngeUnified::set_normal_export(bool p_needed, bool p_wide_roughness) {
	const bool want_wide = p_needed && p_wide_roughness;
	if (compact_normal.is_valid() == p_needed && gbuf0_wide == want_wide) {
		return;
	}
	RD *rd = RD::get_singleton();
	// Only widen transient GBuf0 to RGBA16F when a shader/SSR explicitly requests full 10-bit
	// NORMAL_ROUGHNESS_TEXTURE precision; TSR temporal disocclusion keeps GBuf0 at 32-bpp RGBA8
	// to stay under Mali Valhall's 256-bpp on-chip tile buffer cliff.
	if (gbuf0_wide != want_wide && gbuf0.is_valid()) {
		auto tf = rd->texture_get_format(gbuf0);
		rd->free_rid(gbuf0);
		tf.format = want_wide ? RD::DATA_FORMAT_R16G16B16A16_SFLOAT : RD::DATA_FORMAT_R8G8B8A8_UNORM;
		gbuf0 = rd->texture_create(tf, RD::TextureView());
		gbuf0_wide = want_wide;
	}
	if (compact_normal.is_valid() != p_needed) {
		if (p_needed) {
			compact_normal = render_buffers->create_texture(SNAME("compact_geometry"), SNAME("normal_roughness"),
					RD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32, RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT);
		} else {
			render_buffers->clear_context(SNAME("compact_geometry"));
			compact_normal = RID();
		}
	}
	clear_cached_handles();
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_main_multipass_fb(RID p_output, bool p_use_flora, bool p_flora_desktop_compute, bool p_flora_has_velocity, bool p_water_input, uint32_t p_fog_subpass_mode, uint32_t *r_forward_subpass, uint32_t *r_tile_subpass) {
	ERR_FAIL_NULL_V(render_buffers, RID());
	ensure_allocated(render_buffers->get_base_data_format());

	const RID depth_tex = render_buffers->get_depth_texture();
	RID vis_tex;
	RID vel_tex;
	if (p_use_flora) {
		vis_tex = render_buffers->ensure_flora_vis_texture();
		if (vis_tex.is_valid()) {
			if (p_flora_has_velocity && !p_flora_desktop_compute) {
				if (!render_buffers->has_velocity_buffer(false)) {
					velocity_static_cleared = false;
				}
				render_buffers->ensure_velocity();
				vel_tex = render_buffers->get_velocity_buffer(false);
			}
		} else {
			p_use_flora = false;
		}
	}

	const bool hw_depth_input = SceneShaderAngeUnified::use_hw_depth_input();
	const bool coverage_resolve = p_use_flora && !p_flora_desktop_compute && render_buffers->get_flora_coverage_resolve_callback().is_valid();
	const uint32_t views = render_buffers->get_view_count();
	// Hard-cap total color attachments at 8 (Metal MAX_COLOR_ATTACHMENT_COUNT and RD clear-flag limit)
	// so Apple Tile Imageblock fusion remains active for FloraSubpassResolve on iPhone/iPad.
	// Drop optional tail output first, then transient LitColor; both fall back cleanly to separate passes.
	const bool will_have_flora_vis = p_use_flora && vis_tex.is_valid();
	const bool will_have_flora_vel = will_have_flora_vis && vel_tex.is_valid();
	uint32_t color_att_count = 4u + (hw_depth_input ? 0u : 1u) +
			(will_have_flora_vis ? 1u : 0u) + (will_have_flora_vel ? 1u : 0u) +
			(compact_normal.is_valid() ? 1u : 0u);
	const bool use_output_att = p_output.is_valid() && color_att_count < 8u;
	if (use_output_att) {
		color_att_count++;
	}
	const bool use_transient_lit = (p_fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT) && color_att_count < 8u;

	if (use_output_att && tile_color.is_null()) {
		RD::TextureFormat tf;
		tf.format = allocated_color_format;
		tf.width = allocated_size.x;
		tf.height = allocated_size.y;
		tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_TRANSIENT_BIT;
		tf.is_discardable = true;
		tile_color = RD::get_singleton()->texture_create(tf, RD::TextureView());
		RD::get_singleton()->set_resource_name(tile_color, "Unified transient SceneColor");
	}
	if (use_transient_lit && lit_color.is_null()) {
		RD::TextureFormat tf;
		tf.format = allocated_color_format;
		tf.width = allocated_size.x;
		tf.height = allocated_size.y;
		tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_TRANSIENT_BIT;
		tf.is_discardable = true;
		if (allocated_views > 1) {
			tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
			tf.array_layers = allocated_views;
		}
		lit_color = RD::get_singleton()->texture_create(tf, RD::TextureView());
		RD::get_singleton()->set_resource_name(lit_color, "Unified transient LitColor");
	}
	const RID color_tex = use_output_att ? tile_color : render_buffers->get_internal_texture();
	const RID active_lit_tex = use_transient_lit ? lit_color : RID();
	const RID active_output = use_output_att ? p_output : RID();
	const uint32_t active_fog_mode = use_transient_lit ? p_fog_subpass_mode : (p_fog_subpass_mode == TILE_FOG_SUBPASS_TRANSIENT_LIT ? uint32_t(TILE_FOG_SUBPASS_NONE) : p_fog_subpass_mode);
	const uint32_t fb_idx = (use_output_att ? 1u : 0u) | (p_use_flora ? 2u : 0u) |
			(p_flora_desktop_compute ? 4u : 0u) | (p_flora_has_velocity ? 8u : 0u) |
			(coverage_resolve ? 16u : 0u) | ((curr_depth_ping & 1u) << 5) | (uint32_t(p_water_input) << 6) |
			((active_fog_mode & 3u) << 7);
	MainFBCacheEntry &ce = cached_main_fb[fb_idx];
	if (ce.fb.is_valid() && ce.output == active_output && ce.color_tex == color_tex && ce.depth_tex == depth_tex &&
			ce.gbuf0_rid == gbuf0 && ce.vis_tex == vis_tex && ce.vel_tex == vel_tex && ce.lit_color_rid == active_lit_tex &&
			ce.views == views && RD::get_singleton()->framebuffer_is_valid(ce.fb)) {
		if (r_tile_subpass) {
			*r_tile_subpass = ce.tile_subpass;
		}
		if (r_forward_subpass) {
			*r_forward_subpass = ce.forward_subpass;
		}
		return ce.fb;
	}

	Vector<RID> textures;
	textures.push_back(color_tex); // 0: SceneColor
	textures.push_back(gbuf0); // 1: GBuf0
	textures.push_back(gbuf1); // 2: GBuf1
	textures.push_back(gbuf2); // 3: GBuf2
	if (!hw_depth_input) {
		textures.push_back(gbuf_depth[curr_depth_ping]); // 4: GBufDepth
	}
	const int depth_att = textures.size();
	textures.push_back(depth_tex);

	int vis_att = -1;
	int vel_att = -1;
	if (p_use_flora && vis_tex.is_valid()) {
		vis_att = textures.size();
		textures.push_back(vis_tex);
		if (vel_tex.is_valid()) {
			vel_att = textures.size();
			textures.push_back(vel_tex);
		}
	}
	int compact_att = -1;
	if (compact_normal.is_valid()) {
		compact_att = textures.size();
		textures.push_back(compact_normal);
	}
	int output_att = -1;
	if (use_output_att) {
		output_att = textures.size();
		textures.push_back(active_output);
	}
	int lit_color_att = -1;
	if (use_transient_lit) {
		lit_color_att = textures.size();
		textures.push_back(lit_color);
	}
	const int lighting_color_att = use_transient_lit ? lit_color_att : 0;

	Vector<RD::FramebufferPass> passes;

	// Subpass 0: Opaque & Cutout G-Buffer + Emissive/Unshaded SceneColor (or transient LitColor)
	RD::FramebufferPass pass0;
	pass0.color_attachments.push_back(lighting_color_att);
	pass0.color_attachments.push_back(1);
	pass0.color_attachments.push_back(2);
	pass0.color_attachments.push_back(3);
	if (!hw_depth_input) {
		pass0.color_attachments.push_back(4);
	}
	pass0.depth_attachment = depth_att;
	if (use_transient_lit) {
		pass0.preserve_attachments.push_back(0);
	}
	if (vis_att >= 0) {
		pass0.preserve_attachments.push_back(vis_att);
	}
	if (vel_att >= 0) {
		pass0.preserve_attachments.push_back(vel_att);
	}
	passes.push_back(pass0);

	// Lighting subpass: reads on-chip G-buffer inputs and writes SceneColor (or transient LitColor).
	RD::FramebufferPass pass1;
	pass1.input_attachments.push_back(1);
	pass1.input_attachments.push_back(2);
	pass1.input_attachments.push_back(3);
	pass1.input_attachments.push_back(4);
	pass1.color_attachments.push_back(lighting_color_att);
	if (compact_att >= 0) {
		pass1.color_attachments.push_back(compact_att);
	}
	pass1.depth_attachment = depth_att;
	if (use_transient_lit) {
		pass1.preserve_attachments.push_back(0);
	}
	if (vis_att >= 0 && !coverage_resolve) {
		pass1.preserve_attachments.push_back(vis_att);
	}
	if (vel_att >= 0) {
		pass1.preserve_attachments.push_back(vel_att);
	}

	// Optional dedicated tail Fog/AP/CameraWater subpass (stays 100% on-chip):
	// - DUAL_SRC: single color attachment {0} so Vulkan allows dualSrcBlend even with compact_normal.
	// - METAL_FBFETCH: reads/writes {0} via Apple tile imageblock [[color(0)]], 0 extra slots/bpp.
	// - TRANSIENT_LIT: reads transient lit_color -> writes SceneColor {0} after GBuf0/1 expire (<=160 bpp live).
	const bool has_fog_subpass = (active_fog_mode != TILE_FOG_SUBPASS_NONE);
	RD::FramebufferPass pass_fog;
	if (has_fog_subpass) {
		if (active_fog_mode == TILE_FOG_SUBPASS_DUAL_SRC) {
			pass_fog.input_attachments.push_back(1);
			pass_fog.input_attachments.push_back(2);
			pass_fog.input_attachments.push_back(3);
			pass_fog.input_attachments.push_back(4);
		} else {
			pass_fog.input_attachments.push_back(active_fog_mode == TILE_FOG_SUBPASS_METAL_FBFETCH ? 0 : lit_color_att);
			pass_fog.input_attachments.push_back(3);
			pass_fog.input_attachments.push_back(4);
		}
		pass_fog.color_attachments.push_back(0);
		pass_fog.depth_attachment = depth_att;
		if (vis_att >= 0 && !coverage_resolve) {
			pass_fog.preserve_attachments.push_back(vis_att);
		}
		if (vel_att >= 0) {
			pass_fog.preserve_attachments.push_back(vel_att);
		}
	}

	uint32_t tile_subpass = 0;
	if (!coverage_resolve) {
		tile_subpass = uint32_t(passes.size());
		passes.push_back(pass1);
		if (has_fog_subpass) {
			passes.push_back(pass_fog);
		}
	}

	uint32_t forward_subpass = 0;
	if (p_use_flora) {
		// Flora visibility buffer (R32_UINT VisID + HardwareDepth + Stencil 0x80)
		RD::FramebufferPass pass2;
		pass2.color_attachments.push_back(vis_att);
		pass2.depth_attachment = depth_att;
		pass2.preserve_attachments.push_back(0);
		if (p_water_input && !coverage_resolve) {
			pass2.preserve_attachments.push_back(4);
		}
		if (vel_att >= 0) {
			pass2.preserve_attachments.push_back(vel_att);
		}
		if (coverage_resolve) {
			if (lit_color_att >= 0) {
				pass2.preserve_attachments.push_back(lit_color_att);
			}
			for (int attachment : pass1.input_attachments) {
				if (attachment != depth_att) {
					pass2.preserve_attachments.push_back(attachment);
				}
			}
		}
		passes.push_back(pass2);

		if (!p_flora_desktop_compute) {
			// Single-sample on-chip Flora resolve (subpassLoad(vis_id) + Early-Stencil == 0x80)
			RD::FramebufferPass pass3;
			pass3.input_attachments.push_back(vis_att);
			pass3.color_attachments.push_back(0);
			if (vel_att >= 0) {
				pass3.color_attachments.push_back(vel_att);
			}
			pass3.depth_attachment = depth_att;
			if (p_water_input && !coverage_resolve) {
				pass3.preserve_attachments.push_back(4);
			}
			if (coverage_resolve) {
				// Hardware Early-Stencil ((S & 0x80) == 0) in Tile Lighting culls covered Flora quads
				// before FS launch, so preserve all G-buffer inputs without a dead 3rd MRT write to gbuf2.
				if (lit_color_att >= 0) {
					pass3.preserve_attachments.push_back(lit_color_att);
				}
				for (int attachment : pass1.input_attachments) {
					if (attachment != depth_att) {
						pass3.preserve_attachments.push_back(attachment);
					}
				}
			}
			passes.push_back(pass3);
			if (coverage_resolve) {
				tile_subpass = uint32_t(passes.size());
				passes.push_back(pass1);
				if (has_fog_subpass) {
					passes.push_back(pass_fog);
				}
			}

			// Final Forward Subpass: Sky + Custom-Light Escape Hatch + Sorted Transparents
			RD::FramebufferPass pass4;
			pass4.color_attachments.push_back(0);
			pass4.depth_attachment = depth_att;
			if (p_water_input) {
				pass4.input_attachments.push_back(4);
			}
			if (vel_att >= 0) {
				pass4.preserve_attachments.push_back(vel_att);
			}
			forward_subpass = uint32_t(passes.size());
			passes.push_back(pass4);
		}
	} else {
		// Final Forward Subpass: Sky + Custom-Light Escape Hatch + Sorted Transparents
		RD::FramebufferPass pass2;
		pass2.color_attachments.push_back(0);
		pass2.depth_attachment = depth_att;
		if (p_water_input) {
			pass2.input_attachments.push_back(4);
		}
		forward_subpass = uint32_t(passes.size());
		passes.push_back(pass2);
	}

	if (compact_att >= 0) {
		for (RD::FramebufferPass &pass : passes) {
			if (!pass.color_attachments.has(compact_att)) {
				pass.preserve_attachments.push_back(compact_att);
			}
		}
	}
	if (output_att >= 0) {
		RD::FramebufferPass output;
		output.input_attachments.push_back(0);
		output.color_attachments.push_back(output_att);
		passes.push_back(output);
	}
	RID fb = FramebufferCacheRD::get_singleton()->get_cache_multipass(textures, passes, views);
	ce = { fb, color_tex, depth_tex, gbuf0, vis_tex, vel_tex, active_lit_tex, active_output, views, forward_subpass, tile_subpass };
	if (r_tile_subpass) {
		*r_tile_subpass = tile_subpass;
	}
	if (r_forward_subpass) {
		*r_forward_subpass = forward_subpass;
	}
	return fb;
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_single_forward_fb(bool p_resolve_depth) {
	ERR_FAIL_NULL_V(render_buffers, RID());
	ensure_allocated(render_buffers->get_base_data_format());

	const bool use_msaa = render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
	Vector<RID> textures;
	if (use_msaa) {
		textures.push_back(render_buffers->get_color_msaa());
		textures.push_back(render_buffers->get_depth_msaa());
		textures.push_back(render_buffers->get_internal_texture());
	} else {
		textures.push_back(render_buffers->get_internal_texture());
		textures.push_back(render_buffers->get_depth_texture());
	}

	Vector<RD::FramebufferPass> passes;
	RD::FramebufferPass pass;
	pass.color_attachments.push_back(0);
	pass.depth_attachment = 1;
	if (use_msaa) {
		pass.resolve_attachments.push_back(2);
		if (p_resolve_depth) {
			pass.depth_resolve_attachment = textures.size();
			textures.push_back(render_buffers->get_depth_texture());
		}
	}
	passes.push_back(pass);

	return FramebufferCacheRD::get_singleton()->get_cache_multipass(textures, passes, render_buffers->get_view_count());
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_gbuffer_input_uniform_set(RID p_tile_shader_rd, uint32_t p_pass_slot) {
	const uint32_t ping = curr_depth_ping & 1u;
	GBufferInputUsetEntry &ce = cached_gbuf_input_uset[ping][p_pass_slot];
	const RID depth_rid = get_depth_ping(ping);
	if (ce.uset.is_valid() && ce.shader_rd == p_tile_shader_rd && ce.gbuf0_rid == gbuf0 &&
			ce.gbuf_depth_rid == depth_rid && RD::get_singleton()->uniform_set_is_valid(ce.uset)) {
		return ce.uset;
	}
	RD::Uniform u0(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 0, gbuf0);
	RD::Uniform u1(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 1, gbuf1);
	RD::Uniform u2(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 2, gbuf2);
	RD::Uniform u3(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 3, depth_rid);
	RID uset = UniformSetCacheRD::get_singleton()->get_cache(p_tile_shader_rd, 2, u0, u1, u2, u3);
	ce = { p_tile_shader_rd, gbuf0, depth_rid, uset };
	return uset;
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_fog_compose_input_uniform_set(RID p_tile_shader_rd, RID p_scene_color_in) {
	const uint32_t ping = curr_depth_ping & 1u;
	GBufferInputUsetEntry &ce = cached_gbuf_input_uset[ping][5];
	const RID depth_rid = get_depth_ping(ping);
	if (ce.uset.is_valid() && ce.shader_rd == p_tile_shader_rd && ce.gbuf0_rid == p_scene_color_in &&
			ce.gbuf_depth_rid == depth_rid && RD::get_singleton()->uniform_set_is_valid(ce.uset)) {
		return ce.uset;
	}
	RD::Uniform u0(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 0, p_scene_color_in);
	RD::Uniform u1(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 1, gbuf2);
	RD::Uniform u2(RD::UNIFORM_TYPE_INPUT_ATTACHMENT, 2, depth_rid);
	RID uset = UniformSetCacheRD::get_singleton()->get_cache(p_tile_shader_rd, 2, u0, u1, u2);
	ce = { p_tile_shader_rd, p_scene_color_in, depth_rid, uset };
	return uset;
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::get_motion_vectors_fb(bool p_depth) {
	ERR_FAIL_NULL_V(render_buffers, RID());
	if (!p_depth) {
		const RID velocity = render_buffers->get_velocity_buffer(render_buffers->uses_multisample_motion());
		return velocity.is_valid() ? FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), velocity) : RID();
	}
	if (render_buffers->uses_multisample_motion()) {
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), render_buffers->get_velocity_buffer(true), render_buffers->get_depth_msaa());
	}
	RID velocity = render_buffers->get_velocity_buffer(false);
	RID velocity_depth = render_buffers->get_velocity_depth_buffer();
	if (velocity_depth.is_null()) {
		velocity_depth = render_buffers->get_depth_texture();
	}
	if (velocity.is_valid() && velocity_depth.is_valid()) {
		Vector<RID> textures = { velocity, velocity_depth };
		Vector<RD::FramebufferPass> passes;
		RD::FramebufferPass pass;
		pass.color_attachments.push_back(0);
		pass.depth_attachment = 1;
		passes.push_back(pass);
		return FramebufferCacheRD::get_singleton()->get_cache_multipass(textures, passes, render_buffers->get_view_count());
	}
	return RID();
}

RID RenderAngeUnified::RenderBufferDataAngeUnified::ensure_half_res_alpha_fb(RID &r_color_texture, RID &r_depth_texture, RID &r_depth_fb, Size2i &r_half_size) {
	r_color_texture = RID();
	r_depth_texture = RID();
	r_depth_fb = RID();
	r_half_size = Size2i();
	ERR_FAIL_NULL_V(render_buffers, RID());

	const Size2i internal_size = render_buffers->get_internal_size();
	if (internal_size.x < 2 || internal_size.y < 2) {
		return RID();
	}
	r_half_size = Size2i(MAX(1, internal_size.x / 2), MAX(1, internal_size.y / 2));

	static const StringName kHalfColorName("half_res_alpha_color");
	static const StringName kHalfDepthName("half_res_alpha_depth");

	RID color_tex;
	if (render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, kHalfColorName)) {
		color_tex = render_buffers->get_texture(RB_SCOPE_ANGE_UNIFIED, kHalfColorName);
	} else {
		const uint32_t color_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		color_tex = render_buffers->create_texture(RB_SCOPE_ANGE_UNIFIED, kHalfColorName, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, color_usage, RD::TEXTURE_SAMPLES_1, r_half_size, 1, 1, true, true);
	}

	RID depth_tex;
	if (render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, kHalfDepthName)) {
		depth_tex = render_buffers->get_texture(RB_SCOPE_ANGE_UNIFIED, kHalfDepthName);
	} else {
		const uint32_t depth_usage = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		// Half-res alpha explicitly excludes stencil-enabled shaders; prefer 4 B/px D32_SFLOAT
		// to avoid Metal's silent 8 B/px Depth32Float_Stencil8 promotion from D24_UNORM_S8_UINT.
		const RD::DataFormat depth_fmt = RD::get_singleton()->texture_is_format_supported_for_usage(RD::DATA_FORMAT_D32_SFLOAT, depth_usage)
				? RD::DATA_FORMAT_D32_SFLOAT
				: RenderSceneBuffersRD::get_depth_format(false, false, false);
		depth_tex = render_buffers->create_texture(RB_SCOPE_ANGE_UNIFIED, kHalfDepthName, depth_fmt, depth_usage, RD::TEXTURE_SAMPLES_1, r_half_size, 1, 1, true, true);
	}

	if (color_tex.is_null() || depth_tex.is_null()) {
		return RID();
	}

	r_color_texture = color_tex;
	r_depth_texture = depth_tex;
	r_depth_fb = FramebufferCacheRD::get_singleton()->get_cache(depth_tex);
	half_res_alpha_used_this_frame = true;
	half_res_alpha_idle_frames = 0;
	return FramebufferCacheRD::get_singleton()->get_cache(color_tex, depth_tex);
}

void RenderAngeUnified::RenderBufferDataAngeUnified::tick_half_res_alpha_idle() {
	if (half_res_alpha_used_this_frame) {
		half_res_alpha_used_this_frame = false;
		half_res_alpha_idle_frames = 0;
		return;
	}
	if (!render_buffers) {
		return;
	}
	static const StringName kHalfColorName("half_res_alpha_color");
	static const StringName kHalfDepthName("half_res_alpha_depth");
	if (!render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, kHalfColorName) &&
			!render_buffers->has_texture(RB_SCOPE_ANGE_UNIFIED, kHalfDepthName)) {
		half_res_alpha_idle_frames = 0;
		return;
	}
	constexpr uint32_t kHalfResAlphaIdleReleaseFrames = 120u;
	if (++half_res_alpha_idle_frames >= kHalfResAlphaIdleReleaseFrames) {
		render_buffers->clear_texture(RB_SCOPE_ANGE_UNIFIED, kHalfColorName);
		render_buffers->clear_texture(RB_SCOPE_ANGE_UNIFIED, kHalfDepthName);
		half_res_alpha_idle_frames = 0;
	}
}

RID RenderAngeUnified::reflection_probe_create_framebuffer(RID p_color, RID p_depth) {
	Vector<RID> attachments = { p_color, p_depth };
	return RD::get_singleton()->framebuffer_create(attachments);
}

void RenderAngeUnified::setup_render_buffer_data(Ref<RenderSceneBuffersRD> p_render_buffers) {
	Ref<RenderBufferDataAngeUnified> data;
	data.instantiate();
	p_render_buffers->set_custom_data(RB_SCOPE_ANGE_UNIFIED, data);
}

RD::DataFormat RenderAngeUnified::_render_buffers_get_preferred_color_format() {
	const uint32_t required = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT;
	if (RD::get_singleton()->texture_is_format_supported_for_usage(RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32, required)) {
		return RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32;
	}
	return RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
}

bool RenderAngeUnified::_render_buffers_can_be_storage() {
	// Keep STORAGE_BIT off SceneColor so hardware AFBC/UBWC/AGX Lossless Compression stays active!
	return false;
}

RID RenderAngeUnified::_render_buffers_get_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) {
	if (p_render_buffers.is_valid() && p_render_buffers->has_texture(SNAME("compact_geometry"), SNAME("normal_roughness"))) {
		return p_render_buffers->get_texture(SNAME("compact_geometry"), SNAME("normal_roughness"));
	}
	return RID();
}

RID RenderAngeUnified::_render_buffers_get_particle_collision_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) {
	// RenderAngeUnified stores world-space octahedral compact normals rather than ForwardClustered
	// view-space RGB normals; return RID() so particle collision uses the 3-tap depth-derivative fallback.
	return RID();
}

RID RenderAngeUnified::_render_buffers_get_velocity_texture(Ref<RenderSceneBuffersRD> p_render_buffers) {
	if (p_render_buffers.is_null() || !p_render_buffers->has_velocity_buffer(false)) {
		return RID();
	}
	return p_render_buffers->get_velocity_buffer(false);
}

/* Uniform Sets & Tile Lighting Pipeline */

RID RenderAngeUnified::_get_tile_lighting_shader(uint32_t p_variant) {
	ERR_FAIL_COND_V(p_variant >= TILE_SHADER_VARIANT_MAX, RID());
	_ensure_tile_lighting_shader();
	if (!tile_lighting_shader.is_group_enabled(int(p_variant))) {
		tile_lighting_shader.enable_group(int(p_variant));
	}
	return tile_lighting_shader.version_get_shader(tile_lighting_version, int(p_variant));
}

void RenderAngeUnified::_request_tile_lighting_pipeline(const TilePipelineKey &p_key, bool p_priority) {
	if (tile_lighting_pipelines.has(p_key)) {
		return;
	}
	const RID shader = _get_tile_lighting_shader(p_key.variant);
	ERR_FAIL_COND(shader.is_null());
	const TilePipelineJob job = { p_key, shader, tile_lighting_pipelines.size() + 1u };
	tile_lighting_pipelines.insert(p_key, job);
	tile_pipeline_tasks.compile_pipeline(job, job.id, RSE::PIPELINE_SOURCE_SPECIALIZATION, p_priority);
}

void RenderAngeUnified::_compile_tile_pipeline(TilePipelineJob p_job) {
	const TilePipelineKey &p_key = p_job.key;
	const RID shader_rid = p_job.shader;

	const bool is_fog_compose = p_key.variant == TILE_SHADER_FOG_COMPOSE || p_key.variant == TILE_SHADER_FOG_WATER_COMPOSE;
	const bool is_fog_dual = p_key.variant == TILE_SHADER_FOG;
	const bool base = (p_key.variant >= TILE_SHADER_BASE_FIRST && p_key.variant < TILE_SHADER_LOCAL_FIRST) ||
			(p_key.variant >= TILE_SHADER_INDIRECT_FIRST && p_key.variant < TILE_SHADER_DIR_FIRST);
	const bool directional = p_key.variant >= TILE_SHADER_DIR_FIRST && p_key.variant < TILE_SHADER_FOG;
	const bool local = p_key.variant >= TILE_SHADER_LOCAL_FIRST && p_key.variant < TILE_SHADER_SHARP_FIRST;
	const bool sharp = p_key.variant >= TILE_SHADER_SHARP_FIRST && p_key.variant < TILE_SHADER_INDIRECT_FIRST;
	const bool overwrite_alpha = (base && !p_key.preserve_alpha) || local;
	RD::PipelineColorBlendState::Attachment att;
	if (is_fog_compose) {
		att.enable_blend = false;
	} else {
		att.enable_blend = true;
		// Split Dir/Local passes evaluate direct_ao inline so additive blending works identically on B10G11R11F & RGBA16F.
		att.src_color_blend_factor = RD::BLEND_FACTOR_ONE;
		att.dst_color_blend_factor = is_fog_dual ? RD::BLEND_FACTOR_SRC1_COLOR : RD::BLEND_FACTOR_ONE;
		att.color_blend_op = RD::BLEND_OP_ADD;
		att.src_alpha_blend_factor = overwrite_alpha ? RD::BLEND_FACTOR_ONE : RD::BLEND_FACTOR_ZERO;
		att.dst_alpha_blend_factor = overwrite_alpha ? RD::BLEND_FACTOR_ZERO : RD::BLEND_FACTOR_ONE;
		att.alpha_blend_op = RD::BLEND_OP_ADD;
	}

	RD::PipelineColorBlendState blend;
	blend.attachments.push_back(att);
	if (p_key.has_compact_attachment) {
		RD::PipelineColorBlendState::Attachment normal;
		if (local || sharp || directional) {
			normal.write_r = normal.write_g = normal.write_b = normal.write_a = false;
		}
		blend.attachments.push_back(normal);
	}

	Vector<RD::PipelineSpecializationConstant> specs;
	RD::PipelineSpecializationConstant sc;
	sc.constant_id = 0;
	sc.int_value = p_key.spec_packed_0;
	sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
	specs.push_back(sc);

	sc.constant_id = 1;
	sc.int_value = p_key.spec_packed_1;
	sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
	specs.push_back(sc);

	sc.constant_id = 2;
	sc.float_value = p_key.spec_packed_2;
	sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT;
	specs.push_back(sc);

	sc = {};
	sc.constant_id = 3;
	sc.bool_value = false;
	sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL;
	specs.push_back(sc);

	sc.constant_id = 4;
	sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
	sc.int_value = p_key.view_features;
	specs.push_back(sc);
	if (directional) {
		sc = {};
		sc.constant_id = 8;
		sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL;
		sc.bool_value = p_key.short_shadow_atlas;
		specs.push_back(sc);
	}

	RD::PipelineDepthStencilState depth_stencil;
	// Full-screen triangle emits z = 0.0 (Reversed-Z sky clear = 0.0, opaque geometry > 0.0).
	// 0.0 < stored_depth hardware-culls 100% of sky quads before fragment shader launch.
	depth_stencil.enable_depth_test = true;
	depth_stencil.enable_depth_write = false;
	depth_stencil.depth_compare_operator = RD::COMPARE_OP_LESS;
	if ((p_key.view_features & TILE_EARLY_STENCIL) != 0u) {
		// In coverage_resolve mode, Flora VisBuffer sets stencil bit 0x80 on foreground Flora.
		// Hardware Early-Stencil ((S & 0x80) == 0) culls covered Flora quads before FS launch.
		depth_stencil.enable_stencil = true;
		RD::PipelineDepthStencilState::StencilOperationState sop;
		sop.fail = RD::STENCIL_OP_KEEP;
		sop.pass = RD::STENCIL_OP_KEEP;
		sop.depth_fail = RD::STENCIL_OP_KEEP;
		sop.compare = RD::COMPARE_OP_EQUAL;
		sop.compare_mask = 0x80;
		sop.write_mask = 0x0;
		sop.reference = 0x0;
		depth_stencil.front_op = sop;
		depth_stencil.back_op = sop;
	}

	RID pipe = RD::get_singleton()->render_pipeline_create(
			shader_rid,
			p_key.fb_format,
			RD::INVALID_ID,
			RD::RENDER_PRIMITIVE_TRIANGLES,
			RD::PipelineRasterizationState(),
			RD::PipelineMultisampleState(),
			depth_stencil,
			blend,
			0,
			p_key.subpass,
			specs);
	tile_pipeline_tasks.add_compiled_pipeline(p_job.id, pipe);
}

void RenderAngeUnified::_populate_base_uniforms(LocalVector<RD::Uniform> &r_uniforms, bool p_native_sources) {
	r_uniforms.clear();
	auto *texture_storage = RendererRD::TextureStorage::get_singleton();
	const RID fixed_atlas = p_native_sources ? texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK) : RID();
	const RID fixed_storage = p_native_sources ? native_qualification_zero_storage_buffer : RID();
	const RID fixed_uniform = p_native_sources ? native_qualification_zero_uniform_buffer : RID();

	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(scene_shader.shadow_sampler);
		u.immutable_sampler = true;
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, p_native_sources ? fixed_storage : RendererRD::LightStorage::get_singleton()->get_omni_light_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_native_sources ? fixed_storage : RendererRD::LightStorage::get_singleton()->get_spot_light_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_native_sources ? fixed_storage : RendererRD::LightStorage::get_singleton()->get_area_light_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, p_native_sources ? fixed_storage : RendererRD::LightStorage::get_singleton()->get_reflection_probe_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 7, p_native_sources ? fixed_uniform : RendererRD::LightStorage::get_singleton()->get_directional_light_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, p_native_sources ? fixed_storage : scene_state.lightmap_buffer);
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, p_native_sources ? fixed_storage : scene_state.lightmap_capture_buffer);
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 10, p_native_sources ? fixed_atlas : texture_storage->decal_atlas_get_texture());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 11, p_native_sources ? fixed_atlas : texture_storage->decal_atlas_get_texture_srgb());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 12, p_native_sources ? fixed_storage : texture_storage->get_decal_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_STORAGE_BUFFER, 13, p_native_sources ? fixed_storage : RendererRD::MaterialStorage::get_singleton()->global_shader_uniforms_get_storage_buffer());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_SAMPLER, 14, RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED));
		r_uniforms.push_back(u);
	}
	if (ltc.lut1_texture.is_null() || ltc.lut2_texture.is_null()) {
		int dim = LTC_LUT_DIMENSIONS;
		size_t lut_bytes = size_t(4 * dim * dim) * sizeof(float);
		Vector<uint8_t> d1;
		d1.resize(lut_bytes);
		memcpy(d1.ptrw(), LTC_LUT1, lut_bytes);
		ltc.lut1_texture = RS::get_singleton()->texture_2d_create(Image::create_from_data(dim, dim, false, Image::FORMAT_RGBAF, d1));

		Vector<uint8_t> d2;
		d2.resize(lut_bytes);
		memcpy(d2.ptrw(), LTC_LUT2, lut_bytes);
		ltc.lut2_texture = RS::get_singleton()->texture_2d_create(Image::create_from_data(dim, dim, false, Image::FORMAT_RGBAF, d2));
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 15, texture_storage->texture_get_rd_texture(ltc.lut1_texture));
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 16, texture_storage->texture_get_rd_texture(ltc.lut2_texture));
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 17, p_native_sources ? fixed_atlas : texture_storage->area_light_atlas_get_texture());
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 18, kulla_conty_lut.get_texture());
		r_uniforms.push_back(u);
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 19, water_absorption_lut));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 20, water_textures.detail_atlas));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 21, water_textures.rain_flipbook));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 22, water_textures.breaker_lut));
	}
}

void RenderAngeUnified::base_uniforms_changed() {
	if (render_base_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(render_base_uniform_set)) {
		RD::get_singleton()->free_rid(render_base_uniform_set);
	}
	render_base_uniform_set = RID();
	for (uint32_t i = 0; i < TILE_SHADER_VARIANT_MAX; i++) {
		tile_base_uniform_sets[i] = RID();
	}
}

void RenderAngeUnified::_update_render_base_uniform_set(Error *p_error, Vector<RD::Uniform> *p_native_sources) {
	if (p_native_sources) {
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		if (p_error) {
			*p_error = ERR_UNAVAILABLE;
		}
		return;
#endif
		if (!p_error) {
			return;
		}
		if (!RD::get_singleton() || !RD::get_singleton()->native_immutable_is_render_thread()) {
			*p_error = ERR_UNAUTHORIZED;
			return;
		}
		_ensure_3d_resources();
		if (ltc.lut1_texture.is_null() || ltc.lut2_texture.is_null() ||
				native_qualification_zero_storage_buffer.is_null() || native_qualification_zero_uniform_buffer.is_null()) {
			*p_error = ERR_BUSY;
			return;
		}
		thread_local LocalVector<RD::Uniform> uniforms;
		_populate_base_uniforms(uniforms, true);
		p_native_sources->resize(uniforms.size());
		for (uint32_t i = 0; i < uniforms.size(); ++i) {
			p_native_sources->write[i] = uniforms[i];
		}
		*p_error = OK;
		return;
	}

	_ensure_3d_resources();
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	if (render_base_uniform_set.is_null() || !RD::get_singleton()->uniform_set_is_valid(render_base_uniform_set) || (lightmap_texture_array_version != light_storage->lightmap_array_get_version())) {
		lightmap_texture_array_version = light_storage->lightmap_array_get_version();

		thread_local LocalVector<RD::Uniform> uniforms;
		_populate_base_uniforms(uniforms, false);

		render_base_uniform_set = UniformSetCacheRD::get_singleton()->get_cache_vec(scene_shader.default_shader_rd, SCENE_UNIFORM_SET, uniforms);
		for (uint32_t i = 0; i < TILE_SHADER_VARIANT_MAX; i++) {
			tile_base_uniform_sets[i] = RID();
		}
	}
}

RID RenderAngeUnified::_get_tile_base_uniform_set(uint32_t p_variant, RID p_tile_shader_rd) {
	ERR_FAIL_COND_V(p_variant >= TILE_SHADER_VARIANT_MAX || p_tile_shader_rd.is_null(), RID());
	RID &cached = tile_base_uniform_sets[p_variant];
	if (cached.is_null() || !RD::get_singleton()->uniform_set_is_valid(cached)) {
		thread_local LocalVector<RD::Uniform> uniforms;
		_populate_base_uniforms(uniforms);
		cached = UniformSetCacheRD::get_singleton()->get_cache_vec(p_tile_shader_rd, SCENE_UNIFORM_SET, uniforms);
	}
	return cached;
}

void RenderAngeUnified::_populate_render_pass_uniforms(LocalVector<RD::Uniform> &r_uniforms, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture, bool p_native_sources) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	Ref<RenderBufferDataAngeUnified> rb_data;
	Ref<RenderSceneBuffersRD> rb;
	if (!p_native_sources && p_render_data && p_render_data->render_buffers.is_valid()) {
		rb = p_render_data->render_buffers;
		if (rb->has_custom_data(RB_SCOPE_ANGE_UNIFIED)) {
			rb_data = rb->get_custom_data(RB_SCOPE_ANGE_UNIFIED);
		}
	}

	const RID def_2d_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID def_3d_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_BLACK);
	const RID def_2d_arr_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
	const RID def_2d_arr_white = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	const RID def_depth = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);

	r_uniforms.clear();
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 57, p_native_sources ? def_2d_arr_white : RendererRD::ExposureHistogram::shading_texture(p_render_data && !p_voxel_capture && p_render_data->reflection_probe.is_null() ? rb : Ref<RenderSceneBuffersRD>())));
	if (p_native_sources) {
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 58, def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, def_3d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 61, def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 62, def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 63, def_2d_black));
	} else {
		RD::Uniform plate(RD::UNIFORM_TYPE_TEXTURE, 58, Vector<RID>({ RenderSceneDataRD::cloud_plate_resources(p_render_data ? p_render_data->environment : RID()) }));
		r_uniforms.push_back(plate);
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, NearVolumetricFog::texture(rb.ptr(), false)));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, NearVolumetricFog::texture(rb.ptr(), true)));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 61, p_render_list == RENDER_LIST_ALPHA && water_maps.displacement.is_valid() ? water_maps.displacement : def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 62, p_render_list == RENDER_LIST_ALPHA && water_maps.normal.is_valid() ? water_maps.normal : def_2d_black));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 63, p_render_list == RENDER_LIST_ALPHA && water_maps.planar.is_valid() ? water_maps.planar : def_2d_black));
	}

	for (int eye = 0; eye < 2; eye++) {
		RD::Uniform ap_tex;
		ap_tex.binding = 27 + eye;
		ap_tex.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		ap_tex.append_id((!p_native_sources && p_render_data) ? aerial_perspective.get_texture(eye) : def_3d_black);
		r_uniforms.push_back(ap_tex);
	}

	{
		RD::Uniform u;
		u.binding = 0;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC;
		u.append_id(scene_state.uniform_buffers._get(uint32_t(0u - p_pass_offset)));
		r_uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 1;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
		if (scene_state.instance_buffer[p_render_list].get_size(0u) == 0u) {
			scene_state.instance_buffer[p_render_list].set_storage_size(0u, instance_buffer_min_elements(p_render_list) * sizeof(SceneState::InstanceData));
			scene_state.instance_buffer[p_render_list].prepare_for_upload();
		}
		u.append_id(scene_state.instance_buffer[p_render_list]._get(0u));
		r_uniforms.push_back(u);
	}

	{
		RID rad = p_radiance_texture.is_valid()
				? p_radiance_texture
				: texture_storage->texture_rd_get_default(is_using_radiance_octmap_array() ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, rad));

		RID next_rad;
		if (p_render_data && p_render_data->environment.is_valid()) {
			next_rad = sky.sky_get_next_radiance_texture_rd(environment_get_sky(p_render_data->environment), p_render_data->reflection_probe.is_valid());
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 26, next_rad.is_valid() ? next_rad : rad));
	}

	{
		RID ref_tex = (p_render_data && p_render_data->reflection_probe.is_null() && p_render_data->reflection_atlas.is_valid()) ? light_storage->reflection_atlas_get_texture(p_render_data->reflection_atlas) : RID();
		if (ref_tex.is_null()) {
			ref_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, ref_tex));
	}

	{
		RID sh_tex = (p_render_data && p_render_data->shadow_atlas.is_valid()) ? light_storage->shadow_atlas_get_texture(p_render_data->shadow_atlas) : RID();
		if (sh_tex.is_null()) {
			sh_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, sh_tex));
	}

	{
		RID dsh_tex = (!p_native_sources && p_use_directional_shadow_atlas && light_storage->directional_shadow_get_texture().is_valid())
				? light_storage->directional_shadow_get_texture()
				: def_depth;
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, dsh_tex));
		const RID minmax = (!p_native_sources && p_use_directional_shadow_atlas && shadow_minmax.valid) ? shadow_minmax.texture : def_2d_black;
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 56, minmax));
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 30, p_native_sources ? def_2d_black : shadow_tiles.texture_for(dsh_tex)));
	}

	{
		RD::Uniform u;
		u.binding = 6;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID def_lm = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
		const uint32_t lm_total = scene_state.max_lightmaps * 2;
		for (uint32_t i = 0; i < lm_total; i++) {
			uint32_t cur = i < scene_state.max_lightmaps ? i : i - scene_state.max_lightmaps;
			RID bound = def_lm;
			if (p_render_data && cur < p_render_data->lightmaps->size()) {
				RID base = light_storage->lightmap_instance_get_lightmap((*p_render_data->lightmaps)[cur]);
				RID tex = (i < scene_state.max_lightmaps) ? light_storage->lightmap_get_texture(base) : light_storage->shadowmask_get_texture(base);
				if (tex.is_valid()) {
					bound = texture_storage->texture_get_rd_texture(tex);
				}
			}
			u.append_id(bound);
		}
		r_uniforms.push_back(u);
	}

	{
		RID dtex;
		if (rb.is_valid() && rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)) {
			dtex = rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH);
		} else {
			dtex = texture_storage->texture_rd_get_default(p_is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_DEPTH : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, dtex));
	}

	{
		RID ctex = rb_data.is_valid() ? rb->get_back_buffer_texture() : RID();
		if (ctex.is_null()) {
			ctex = texture_storage->texture_rd_get_default(p_is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_DEPTH : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, ctex));
		RID normal = (p_render_list == RENDER_LIST_ALPHA || p_render_list == RENDER_LIST_ALPHA_AFTER_DOF) ? _render_buffers_get_normal_texture(rb) : RID();
		if (normal.is_null()) {
			normal = texture_storage->texture_rd_get_default(p_is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 55, normal));
	}

	{
		RSE::CanvasItemTextureFilter df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
		switch (decals_get_filter()) {
			case RSE::DECAL_FILTER_NEAREST:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST;
				break;
			case RSE::DECAL_FILTER_LINEAR:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR;
				break;
			case RSE::DECAL_FILTER_NEAREST_MIPMAPS:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
				break;
			case RSE::DECAL_FILTER_LINEAR_MIPMAPS:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
				break;
			case RSE::DECAL_FILTER_NEAREST_MIPMAPS_ANISOTROPIC:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC;
				break;
			case RSE::DECAL_FILTER_LINEAR_MIPMAPS_ANISOTROPIC:
				df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC;
				break;
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 11, p_samplers.get_sampler(df, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED)));
	}

	{
		RSE::CanvasItemTextureFilter pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
		switch (light_projectors_get_filter()) {
			case RSE::LIGHT_PROJECTOR_FILTER_NEAREST:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST;
				break;
			case RSE::LIGHT_PROJECTOR_FILTER_LINEAR:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR;
				break;
			case RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
				break;
			case RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
				break;
			case RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS_ANISOTROPIC:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC;
				break;
			case RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS_ANISOTROPIC:
				pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC;
				break;
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 12, p_samplers.get_sampler(pf, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED)));
	}

	p_samplers.append_uniforms(r_uniforms, 13);

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	{
		RID fb_buf = TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid();
		if (fb_buf.is_null()) {
			fb_buf = scene_shader.default_vec4_xform_buffer;
		}
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, fb_buf));
	}
#endif

	// Unified Lighting & GI bindings [29, 32..38]:
	// Secondary passes (shadow cascades, RSM, local shadow atlas, material/uv2) pass p_render_data == nullptr;
	// bind neutral read-only defaults there so a shadow/RSM draw list never binds its own attachment parent texture!
	const bool sample_unified_buffers = (!p_native_sources && p_render_data != nullptr);
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 29, p_native_sources ? native_qualification_zero_uniform_buffer : unified_params_ubo));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 32, sample_unified_buffers ? hybrid_gi.get_irradiance_l0_texture() : def_3d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 33, sample_unified_buffers ? hybrid_gi.get_direction_l1_texture() : def_3d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 34, p_native_sources ? def_2d_black : ((sample_unified_buffers && current_screen_gi.short_range.is_valid()) ? current_screen_gi.short_range : hybrid_gi.get_fallback_screen_gi_texture())));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 35, p_native_sources ? native_qualification_zero_storage_buffer : zbin_light_grid.get_buffer()));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, (sample_unified_buffers && rb.is_valid() && rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED && current_prev_depth_tex.is_valid()) ? current_prev_depth_tex : def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 37, p_native_sources ? def_2d_black : ((sample_unified_buffers && current_screen_gi.bent_normal.is_valid()) ? current_screen_gi.bent_normal : hybrid_gi.get_fallback_bent_texture())));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 38, (sample_unified_buffers && current_screen_gi.linear_depth.is_valid()) ? current_screen_gi.linear_depth : def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 39, (sample_unified_buffers && world_voxels.is_valid()) ? world_voxels.get_probes() : def_3d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_native_sources ? native_qualification_zero_storage_buffer : world_voxels.get_geometry(p_voxel_capture)));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 41, p_native_sources ? native_qualification_zero_uniform_buffer : world_voxels.get_params(p_voxel_capture)));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 42, sample_unified_buffers && current_screen_gi.radiance.is_valid() ? current_screen_gi.radiance : def_2d_black));
	for (int binding = 43; binding <= WaterRenderContract::reflection; ++binding) {
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, binding, def_2d_black));
	}
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::caustics, sample_unified_buffers && current_water_caustics.is_valid() ? current_water_caustics : def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::height_grid, sample_unified_buffers && current_water_height.is_valid() ? current_water_height : def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::shafts, sample_unified_buffers && current_water_shafts.is_valid() ? current_water_shafts : def_2d_arr_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::scene_color_full, def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::wave_field, sample_unified_buffers && current_water_wave.is_valid() ? current_water_wave : def_2d_black));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::reflection_guide, def_2d_black));
}

RID RenderAngeUnified::fog_terrain_texture(const RenderSceneBuffersRD *p_buffers) const {
	RID terrain = p_buffers ? p_buffers->get_atmosphere_terrain() : RID();
	return terrain.is_valid() && RD::get_singleton()->texture_is_valid(terrain) ? terrain : RendererRD::TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
}

void RenderAngeUnified::_build_base_render_pass_uset_key(RenderPassUsetKey &r_key, RID p_shader_rd, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture) {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	Ref<RenderBufferDataAngeUnified> rb_data;
	Ref<RenderSceneBuffersRD> rb;
	if (p_render_data && p_render_data->render_buffers.is_valid()) {
		rb = p_render_data->render_buffers;
		if (rb->has_custom_data(RB_SCOPE_ANGE_UNIFIED)) {
			rb_data = rb->get_custom_data(RB_SCOPE_ANGE_UNIFIED);
		}
	}

	if (scene_state.instance_buffer[p_render_list].get_size(0u) == 0u) {
		scene_state.instance_buffer[p_render_list].set_storage_size(0u, instance_buffer_min_elements(p_render_list) * sizeof(SceneState::InstanceData));
		scene_state.instance_buffer[p_render_list].prepare_for_upload();
	}

	r_key = RenderPassUsetKey{};
	r_key.pre_exposure = RendererRD::ExposureHistogram::shading_texture(
			p_render_data && !p_voxel_capture && p_render_data->reflection_probe.is_null() ? rb : Ref<RenderSceneBuffersRD>());
	r_key.shader_rd = p_shader_rd;

	const RID def_3d_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_BLACK);
	const RID def_2d_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID def_depth = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
	const RID def_2d_arr_black = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);

	r_key.near_volume = NearVolumetricFog::texture(rb.ptr(), false);
	r_key.near_shafts = NearVolumetricFog::texture(rb.ptr(), true);
	r_key.water.displacement = p_render_list == RENDER_LIST_ALPHA && water_maps.displacement.is_valid() ? water_maps.displacement : def_2d_black;
	r_key.water.normal = p_render_list == RENDER_LIST_ALPHA && water_maps.normal.is_valid() ? water_maps.normal : def_2d_black;
	r_key.water.planar = p_render_list == RENDER_LIST_ALPHA && water_maps.planar.is_valid() ? water_maps.planar : def_2d_black;
	r_key.cloud_plate = RenderSceneDataRD::cloud_plate_resources(p_render_data ? p_render_data->environment : RID());
	for (int eye = 0; eye < 2; eye++) {
		r_key.ap_tex[eye] = p_render_data ? aerial_perspective.get_texture(eye) : def_3d_black;
	}
	r_key.scene_ubo = scene_state.uniform_buffers._get(uint32_t(0u - p_pass_offset));
	r_key.inst_buf = scene_state.instance_buffer[p_render_list]._get(0u);

	r_key.rad = p_radiance_texture.is_valid()
			? p_radiance_texture
			: (is_using_radiance_octmap_array() ? def_2d_arr_black : def_2d_black);
	RID next_rad;
	if (p_render_data && p_render_data->environment.is_valid()) {
		next_rad = sky.sky_get_next_radiance_texture_rd(environment_get_sky(p_render_data->environment), p_render_data->reflection_probe.is_valid());
	}
	r_key.next_rad = next_rad.is_valid() ? next_rad : r_key.rad;

	r_key.ref_tex = (p_render_data && p_render_data->reflection_probe.is_null() && p_render_data->reflection_atlas.is_valid()) ? light_storage->reflection_atlas_get_texture(p_render_data->reflection_atlas) : RID();
	if (r_key.ref_tex.is_null()) {
		r_key.ref_tex = def_2d_arr_black;
	}

	r_key.sh_tex = (p_render_data && p_render_data->shadow_atlas.is_valid()) ? light_storage->shadow_atlas_get_texture(p_render_data->shadow_atlas) : RID();
	if (r_key.sh_tex.is_null()) {
		r_key.sh_tex = def_depth;
	}

	r_key.dsh_tex = (p_use_directional_shadow_atlas && light_storage->directional_shadow_get_texture().is_valid())
			? light_storage->directional_shadow_get_texture()
			: def_depth;
	r_key.dsh_minmax = p_use_directional_shadow_atlas && shadow_minmax.valid ? shadow_minmax.texture : def_2d_black;
	r_key.dsh_tiles = shadow_tiles.texture_for(r_key.dsh_tex);

	const RID def_lm = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	const uint32_t lm_count = p_render_data ? (uint32_t)p_render_data->lightmaps->size() : 0u;
	for (uint32_t i = 0; i < MAX_LIGHTMAPS * 2; i++) {
		const uint32_t cur = i < MAX_LIGHTMAPS ? i : i - MAX_LIGHTMAPS;
		RID bound = def_lm;
		if (cur < lm_count) {
			RID base = light_storage->lightmap_instance_get_lightmap((*p_render_data->lightmaps)[cur]);
			RID tex = (i < MAX_LIGHTMAPS) ? light_storage->lightmap_get_texture(base) : light_storage->shadowmask_get_texture(base);
			if (tex.is_valid()) {
				bound = texture_storage->texture_get_rd_texture(tex);
			}
		}
		r_key.lightmaps[i] = bound;
	}

	if (rb.is_valid() && rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)) {
		r_key.dtex = rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH);
	} else {
		r_key.dtex = p_is_multiview ? texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_DEPTH) : def_depth;
	}

	r_key.ctex = rb_data.is_valid() ? rb->get_back_buffer_texture() : RID();
	r_key.normal_roughness = (p_render_list == RENDER_LIST_ALPHA || p_render_list == RENDER_LIST_ALPHA_AFTER_DOF) ? _render_buffers_get_normal_texture(rb) : RID();
	if (r_key.normal_roughness.is_null()) {
		r_key.normal_roughness = p_is_multiview ? texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK) : def_2d_black;
	}
	if (r_key.ctex.is_null()) {
		r_key.ctex = p_is_multiview ? texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_DEPTH) : def_2d_black;
	}

	RSE::CanvasItemTextureFilter df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
	switch (decals_get_filter()) {
		case RSE::DECAL_FILTER_NEAREST:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST;
			break;
		case RSE::DECAL_FILTER_LINEAR:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR;
			break;
		case RSE::DECAL_FILTER_NEAREST_MIPMAPS:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
			break;
		case RSE::DECAL_FILTER_LINEAR_MIPMAPS:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
			break;
		case RSE::DECAL_FILTER_NEAREST_MIPMAPS_ANISOTROPIC:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC;
			break;
		case RSE::DECAL_FILTER_LINEAR_MIPMAPS_ANISOTROPIC:
			df = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC;
			break;
	}
	r_key.decal_sampler = p_samplers.get_sampler(df, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	RSE::CanvasItemTextureFilter pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
	switch (light_projectors_get_filter()) {
		case RSE::LIGHT_PROJECTOR_FILTER_NEAREST:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST;
			break;
		case RSE::LIGHT_PROJECTOR_FILTER_LINEAR:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR;
			break;
		case RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
			break;
		case RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
			break;
		case RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS_ANISOTROPIC:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC;
			break;
		case RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS_ANISOTROPIC:
			pf = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC;
			break;
	}
	r_key.proj_sampler = p_samplers.get_sampler(pf, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	memcpy(r_key.sampler_rids, p_samplers.rids, sizeof(r_key.sampler_rids));

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	r_key.fb_buf = TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid();
	if (r_key.fb_buf.is_null()) {
		r_key.fb_buf = scene_shader.default_vec4_xform_buffer;
	}
#endif

	const bool sample_unified_buffers = (p_render_data != nullptr);
	r_key.unified_ubo = unified_params_ubo;
	r_key.gi_l0 = sample_unified_buffers ? hybrid_gi.get_irradiance_l0_texture() : def_3d_black;
	r_key.gi_l1 = sample_unified_buffers ? hybrid_gi.get_direction_l1_texture() : def_3d_black;
	r_key.short_range = (sample_unified_buffers && current_screen_gi.short_range.is_valid()) ? current_screen_gi.short_range : hybrid_gi.get_fallback_screen_gi_texture();
	r_key.zbin_buf = zbin_light_grid.get_buffer();
	r_key.prev_depth = (sample_unified_buffers && rb.is_valid() && rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED && current_prev_depth_tex.is_valid()) ? current_prev_depth_tex : def_2d_black;
	if (p_render_list == RENDER_LIST_ALPHA) {
		r_key.prev_depth = transparent_hiz.is_valid() ? transparent_hiz : def_2d_black;
	}
	r_key.bent_normal = (sample_unified_buffers && current_screen_gi.bent_normal.is_valid()) ? current_screen_gi.bent_normal : hybrid_gi.get_fallback_bent_texture();
	r_key.lin_depth = (sample_unified_buffers && current_screen_gi.linear_depth.is_valid()) ? current_screen_gi.linear_depth : def_2d_black;
	r_key.voxel_probes = (sample_unified_buffers && world_voxels.is_valid()) ? world_voxels.get_probes() : def_3d_black;
	r_key.voxel_geom = world_voxels.get_geometry(p_voxel_capture);
	r_key.voxel_params = world_voxels.get_params(p_voxel_capture);
	r_key.screen_rad = (sample_unified_buffers && current_screen_gi.radiance.is_valid()) ? current_screen_gi.radiance : def_2d_black;
	r_key.lake_reflection = r_key.water_depth = r_key.water_hiz = r_key.water_radiance = def_2d_black;
	r_key.water_reflection_guide = r_key.water_reflection_resolved = r_key.water_scene_color_full = def_2d_black;
	r_key.water_caustics_map = sample_unified_buffers && current_water_caustics.is_valid() ? current_water_caustics : def_2d_black;
	r_key.water_height_grid = sample_unified_buffers && current_water_height.is_valid() ? current_water_height : def_2d_black;
	r_key.water_wave_field = sample_unified_buffers && current_water_wave.is_valid() ? current_water_wave : def_2d_black;
	r_key.water_shafts = sample_unified_buffers && current_water_shafts.is_valid() ? current_water_shafts : def_2d_arr_black;
}

RID RenderAngeUnified::_resolve_cached_render_pass_uset(const RenderPassUsetKey &p_key, uint32_t p_bucket, const RendererRD::MaterialStorage::Samplers &p_samplers) {
	RD *rd = RD::get_singleton();
	for (int w = 0; w < 2; w++) {
		const RenderPassUsetMemoEntry &me = rp_uset_memo[p_bucket][w];
		if (me.uset.is_valid() && memcmp(&me.key, &p_key, sizeof(p_key)) == 0 && rd->uniform_set_is_valid(me.uset)) {
			return me.uset;
		}
	}

	// Cache miss: populate persistent template (zero Vector<RID> reallocation on binding 6).
	if (!rp_uniform_template_initialized) {
		rp_uniform_template.clear();
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 27, p_key.ap_tex[0]));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 28, p_key.ap_tex[1]));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC, 0, p_key.scene_ubo));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC, 1, p_key.inst_buf));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_key.rad));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 26, p_key.next_rad));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, p_key.ref_tex));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, p_key.sh_tex));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, p_key.dsh_tex));
		{
			RD::Uniform u;
			u.binding = 6;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			for (uint32_t i = 0; i < MAX_LIGHTMAPS * 2; i++) {
				u.append_id(p_key.lightmaps[i]);
			}
			rp_uniform_template.push_back(u);
		}
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, p_key.dtex));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, p_key.ctex));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 11, p_key.decal_sampler));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 12, p_key.proj_sampler));
		p_samplers.append_uniforms(rp_uniform_template, 13);
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, p_key.fb_buf));
#endif
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 29, p_key.unified_ubo));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 30, p_key.dsh_tiles));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 32, p_key.gi_l0));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 33, p_key.gi_l1));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 34, p_key.short_range));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 35, p_key.zbin_buf));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, p_key.prev_depth));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 37, p_key.bent_normal));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 38, p_key.lin_depth));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 39, p_key.voxel_probes));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_key.voxel_geom));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 41, p_key.voxel_params));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 42, p_key.screen_rad));
		rp_uniform_template.push_back(RD::Uniform(p_key.water_input.is_valid() ? RD::UNIFORM_TYPE_INPUT_ATTACHMENT : RD::UNIFORM_TYPE_TEXTURE, 43, p_key.water_input.is_valid() ? p_key.water_input : p_key.water_depth));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 44, p_key.water_hiz));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 45, p_key.water_radiance));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 46, p_key.lake_reflection));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::reflection, p_key.water_reflection_resolved));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::caustics, p_key.water_caustics_map));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::height_grid, p_key.water_height_grid));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::shafts, p_key.water_shafts));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::scene_color_full, p_key.water_scene_color_full));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::wave_field, p_key.water_wave_field));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::reflection_guide, p_key.water_reflection_guide));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 57, p_key.pre_exposure));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 55, p_key.normal_roughness));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 56, p_key.dsh_minmax));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 58, p_key.cloud_plate));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, p_key.near_volume));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, p_key.near_shafts));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 61, p_key.water.displacement));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 62, p_key.water.normal));
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 63, p_key.water.planar));
		rp_uniform_template_initialized = true;
	} else {
		uint32_t idx = 0;
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 27, p_key.ap_tex[0]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 28, p_key.ap_tex[1]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC, 0, p_key.scene_ubo);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC, 1, p_key.inst_buf);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_key.rad);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 26, p_key.next_rad);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, p_key.ref_tex);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, p_key.sh_tex);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, p_key.dsh_tex);
		{
			RD::Uniform &u = rp_uniform_template[idx++];
			for (uint32_t i = 0; i < MAX_LIGHTMAPS * 2; i++) {
				u.set_id(i, p_key.lightmaps[i]);
			}
		}
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, p_key.dtex);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, p_key.ctex);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 11, p_key.decal_sampler);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 12, p_key.proj_sampler);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 13, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 14, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 15, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 16, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 17, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 18, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC][RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 19, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 20, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 21, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 22, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 23, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 24, p_samplers.rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC][RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED]);
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, p_key.fb_buf);
#endif
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 29, p_key.unified_ubo);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 30, p_key.dsh_tiles);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 32, p_key.gi_l0);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 33, p_key.gi_l1);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 34, p_key.short_range);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 35, p_key.zbin_buf);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, p_key.prev_depth);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 37, p_key.bent_normal);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 38, p_key.lin_depth);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 39, p_key.voxel_probes);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_key.voxel_geom);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 41, p_key.voxel_params);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 42, p_key.screen_rad);
		rp_uniform_template[idx++] = RD::Uniform(p_key.water_input.is_valid() ? RD::UNIFORM_TYPE_INPUT_ATTACHMENT : RD::UNIFORM_TYPE_TEXTURE, 43, p_key.water_input.is_valid() ? p_key.water_input : p_key.water_depth);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 44, p_key.water_hiz);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 45, p_key.water_radiance);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 46, p_key.lake_reflection);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::reflection, p_key.water_reflection_resolved);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::caustics, p_key.water_caustics_map);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::height_grid, p_key.water_height_grid);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::shafts, p_key.water_shafts);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::scene_color_full, p_key.water_scene_color_full);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::wave_field, p_key.water_wave_field);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, WaterRenderContract::reflection_guide, p_key.water_reflection_guide);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 57, p_key.pre_exposure);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 55, p_key.normal_roughness);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 56, p_key.dsh_minmax);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 58, p_key.cloud_plate);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, p_key.near_volume);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, p_key.near_shafts);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 61, p_key.water.displacement);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 62, p_key.water.normal);
		rp_uniform_template[idx++] = RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 63, p_key.water.planar);
	}

	if (p_key.water_dispatch.is_valid()) {
		rp_uniform_template.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 54, p_key.water_dispatch));
	}
	RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(p_key.shader_rd, RENDER_PASS_UNIFORM_SET, rp_uniform_template);
	if (p_key.water_dispatch.is_valid()) {
		rp_uniform_template.resize(rp_uniform_template.size() - 1);
	}
	const uint8_t way = rp_uset_memo_next[p_bucket] & 1u;
	rp_uset_memo_next[p_bucket] = way ^ 1u;
	rp_uset_memo[p_bucket][way].key = p_key;
	rp_uset_memo[p_bucket][way].uset = uset;
	return uset;
}

RID RenderAngeUnified::_get_cached_render_pass_uniform_set(RID p_shader_rd, RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, bool p_voxel_capture, RID p_scene_ubo_override) {
	RenderPassUsetKey key;
	_build_base_render_pass_uset_key(key, p_shader_rd, p_render_list, p_render_data, p_is_multiview, p_radiance_texture, p_samplers, p_use_directional_shadow_atlas, p_pass_offset, p_voxel_capture);
	if (p_scene_ubo_override.is_valid()) {
		key.scene_ubo = p_scene_ubo_override;
	}

	// Fast 2-way ping-pong associative bucket keyed by pass identity + shader so alternating frames hit 100%.
	uint32_t bh = hash_murmur3_one_64(p_shader_rd.get_id());
	bh = hash_murmur3_one_32((uint32_t(p_render_list) << 8) | (p_pass_offset & 0x3Fu) | (p_voxel_capture ? 0x40u : 0u) | (p_use_directional_shadow_atlas ? 0x80u : 0u), bh);
	bh = hash_murmur3_one_64(key.scene_ubo.get_id(), bh);
	const uint32_t bucket = hash_fmix32(bh) & (RP_USET_MEMO_HASH_BUCKETS - 1u);

	return _resolve_cached_render_pass_uset(key, bucket, p_samplers);
}

RID RenderAngeUnified::_setup_render_pass_uniform_set(RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, bool p_use_directional_shadow_atlas, uint32_t p_pass_offset, Error *p_error, Vector<RD::Uniform> *p_native_sources) {
	if (p_native_sources) {
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		if (p_error) {
			*p_error = ERR_UNAVAILABLE;
		}
		return RID();
#endif
		if (!p_error) {
			return RID();
		}
		if (!RD::get_singleton() || !RD::get_singleton()->native_immutable_is_render_thread()) {
			*p_error = ERR_UNAUTHORIZED;
			return RID();
		}
		if (p_render_list < 0 || p_render_list >= RENDER_LIST_MAX ||
				scene_state.instance_buffer[p_render_list]._get_if_ready(0u).is_null() ||
				scene_state.uniform_buffers._get_if_ready(uint32_t(0u - p_pass_offset)).is_null() ||
				native_qualification_zero_storage_buffer.is_null() || native_qualification_zero_uniform_buffer.is_null()) {
			*p_error = ERR_BUSY;
			return RID();
		}
		thread_local LocalVector<RD::Uniform> uniforms;
		_populate_render_pass_uniforms(uniforms, p_render_list, nullptr, p_is_multiview, RID(), p_samplers, false, p_pass_offset, false, true);
		p_native_sources->resize(uniforms.size());
		for (uint32_t i = 0; i < uniforms.size(); ++i) {
			p_native_sources->write[i] = uniforms[i];
		}
		*p_error = OK;
		return RID();
	}
	return _get_cached_render_pass_uniform_set(scene_shader.default_shader_rd, p_render_list, p_render_data, p_is_multiview, p_radiance_texture, p_samplers, p_use_directional_shadow_atlas, p_pass_offset, false);
}

RID RenderAngeUnified::_setup_tile_lighting_pass_uniform_set(const RenderDataRD *p_render_data, bool p_is_multiview, RID p_tile_shader_rd, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers) {
	const bool use_dir_shadow = (p_render_data != nullptr && p_render_data->directional_light_count > 0);
	return _get_cached_render_pass_uniform_set(p_tile_shader_rd, RENDER_LIST_OPAQUE, p_render_data, p_is_multiview, p_radiance_texture, p_samplers, use_dir_shadow, 0u, false);
}

void RenderAngeUnified::_setup_lightmaps(const RenderDataRD *p_render_data, const PagedArray<RID> &p_lightmaps, const Transform3D &p_cam_transform) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	scene_state.lightmaps_used = 0;
	for (int i = 0; i < (int)p_lightmaps.size() && i < (int)scene_state.max_lightmaps; i++) {
		RID lightmap = light_storage->lightmap_instance_get_lightmap(p_lightmaps[i]);
		Basis to_lm = (light_storage->lightmap_instance_get_transform(p_lightmaps[i]).basis.inverse() * p_cam_transform.basis).inverse().transposed();
		RendererRD::MaterialStorage::store_transform_3x3(to_lm, scene_state.lightmaps[i].normal_xform_and_specular_intensity);

		Vector2i sz = light_storage->lightmap_get_light_texture_size(lightmap);
		scene_state.lightmaps[i].texture_size[0] = sz[0];
		scene_state.lightmaps[i].texture_size[1] = sz[1];
		scene_state.lightmaps[i].exposure_normalization = 1.0f;
		scene_state.lightmaps[i].flags = light_storage->lightmap_get_shadowmask_mode(lightmap);
		if (p_render_data->camera_attributes.is_valid()) {
			float baked_exp = light_storage->lightmap_get_baked_exposure_normalization(lightmap);
			float enf = RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
			scene_state.lightmaps[i].exposure_normalization = enf / MAX(baked_exp, 1e-6f);
		}
		scene_state.lightmap_ids[i] = p_lightmaps[i];
		scene_state.lightmap_has_sh[i] = light_storage->lightmap_uses_spherical_harmonics(lightmap);
		scene_state.lightmaps_used++;
	}
	if (scene_state.lightmaps_used > 0) {
		RD::get_singleton()->buffer_update(scene_state.lightmap_buffer, 0, sizeof(LightmapData) * scene_state.lightmaps_used, scene_state.lightmaps);
	}
}
