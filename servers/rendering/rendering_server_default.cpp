/**************************************************************************/
/*  rendering_server_default.cpp                                          */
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

#include "rendering_server_default.h"

#include "core/extension/gdextension_library_exit_guard.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "core/profiling/profiling.h"
#include "servers/display/display_server.h"
#include "servers/rendering/render_capture_test_hooks.h" // IWYU pragma: keep
#include "servers/rendering/renderer_canvas_cull.h"
#include "servers/rendering/renderer_rd/storage_rd/scene_connect_config.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_globals.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep

#ifndef XR_DISABLED
#include "servers/xr/xr_server.h"
#endif

// careful, these may run in different threads than the rendering server

int RenderingServerDefault::changes = 0;

/* EXTERNAL PARTICLE OUTPUT */

namespace {
Dictionary external_output_wrong_thread() {
	Dictionary result;
	result["error"] = ERR_UNAVAILABLE;
	result["detail"] = StringName("render_thread_required");
	return result;
}
} // namespace

Dictionary RenderingServerDefault::particles_external_create(const Dictionary &p_config) {
	if (!is_on_render_thread()) {
		return external_output_wrong_thread();
	}
	return RSG::particles_storage->particles_external_create(p_config);
}

Dictionary RenderingServerDefault::particles_external_acquire(RID p_particles, const Dictionary &p_request) {
	if (!is_on_render_thread()) {
		return external_output_wrong_thread();
	}
	return RSG::particles_storage->particles_external_acquire(p_particles, p_request);
}

Dictionary RenderingServerDefault::particles_external_seal(RID p_particles, const PackedByteArray &p_lease_token, const Dictionary &p_seal) {
	if (!is_on_render_thread()) {
		return external_output_wrong_thread();
	}
	return RSG::particles_storage->particles_external_seal(p_particles, p_lease_token, p_seal);
}

Error RenderingServerDefault::particles_external_cancel(RID p_particles, const PackedByteArray &p_lease_token) {
	if (!is_on_render_thread()) {
		return ERR_UNAVAILABLE;
	}
	return RSG::particles_storage->particles_external_cancel(p_particles, p_lease_token);
}

Error RenderingServerDefault::particles_external_withdraw(RID p_particles, const PackedByteArray &p_generation) {
	if (!is_on_render_thread()) {
		return ERR_UNAVAILABLE;
	}
	return RSG::particles_storage->particles_external_withdraw(p_particles, p_generation);
}

Dictionary RenderingServerDefault::particles_scene_connect(RID p_receiver_instance, const Dictionary &p_config) {
	Dictionary result;
	result["error"] = ERR_UNAVAILABLE;
	result["detail"] = StringName("WaitingPhase");
	if (!is_on_render_thread()) {
		return result;
	}
	RendererRD::SceneConnectConfig config;
	StringName detail;
	if (!RendererRD::SceneConnectConfig::parse(p_config, config, detail)) {
		result["error"] = ERR_INVALID_PARAMETER;
		result["detail"] = detail;
		return result;
	}
	GDExtensionSceneOpaque32V1 connection{};
	uint64_t epoch = 0;
	const Error error = GDExtensionDeviceExit::Registry::scene_connect_current(p_receiver_instance, config, connection, epoch, detail);
	result["error"] = error;
	result["detail"] = detail;
	if (error != OK) {
		return result;
	}
	PackedByteArray token, encoded_epoch;
	token.resize(sizeof(connection.bytes));
	memcpy(token.ptrw(), connection.bytes, sizeof(connection.bytes));
	encoded_epoch.resize(8);
	for (uint32_t i = 0; i < 8; ++i) {
		encoded_epoch.set(i, uint8_t(epoch >> (8 * i)));
	}
	result["connection"] = token;
	result["connection_epoch"] = encoded_epoch;
	result["state"] = StringName("Connected");
	return result;
}

Dictionary RenderingServerDefault::particles_external_poll(RID p_particles, const PackedByteArray &p_generation) {
	if (!is_on_render_thread()) {
		return external_output_wrong_thread();
	}
	return RSG::particles_storage->particles_external_poll(p_particles, p_generation);
}

/* FREE */

void RenderingServerDefault::_free(RID p_rid) {
	if (unlikely(p_rid.is_null())) {
		return;
	}
	if (RSG::utilities->free(p_rid)) {
		return;
	}
	if (RSG::canvas->free(p_rid)) {
		return;
	}
	if (RSG::viewport->free(p_rid)) {
		return;
	}
	if (RSG::scene->free(p_rid)) {
		return;
	}
}

/* EVENT QUEUING */

void RenderingServerDefault::request_frame_drawn_callback(const Callable &p_callable) {
	frame_drawn_callbacks.push_back(p_callable);
}

#if defined(__ANDROID__)
#include <android/trace.h>
#include <cstdio>

// Temporary QA capture. Read retired slots, never wait on the GPU.
namespace D25Sample {
static thread_local RenderingDevice *rd = nullptr;
static thread_local unsigned seq = 0;
static thread_local bool detail = false;

static void record(unsigned point) {
	char name[44];
	const int n = std::snprintf(name, sizeof(name), "D25/%u/%c/%u", seq, detail ? 'B' : 'A', point);
	if (n > 0 && static_cast<unsigned>(n) < sizeof(name)) {
		rd->capture_timestamp(name);
	}
}

void boundary(unsigned point) {
	if (rd && detail) {
		record(point);
	}
}

static void begin(bool disabled) {
	rd = nullptr;
	detail = false;
	if (disabled || !ATrace_isEnabled()) {
		return;
	}
	rd = RenderingDevice::get_singleton();
	if (!rd) {
		return;
	}
	static thread_local uint64_t last_frame = ~uint64_t(0);
	const uint64_t frame = rd->get_captured_timestamps_frame();
	if (frame != last_frame) {
		last_frame = frame;
		const unsigned count = rd->get_captured_timestamps_count();
		for (unsigned i = 0; i < count; ++i) {
			const String name = rd->get_captured_timestamp_name(i);
			if (!name.begins_with("D25/")) {
				continue;
			}
			char text[124];
			const int n = std::snprintf(text, sizeof(text), "D25 %llu %u %llu %llu %s",
					static_cast<unsigned long long>(frame), i,
					static_cast<unsigned long long>(rd->get_captured_timestamp_gpu_time(i)),
					static_cast<unsigned long long>(rd->get_captured_timestamp_cpu_time(i)),
					name.utf8().get_data());
			if (n > 0 && static_cast<unsigned>(n) < sizeof(text)) {
				ATrace_beginSection(text);
				ATrace_endSection();
			}
		}
	}
	static thread_local unsigned next = 0;
	seq = next++;
	detail = ((0x6996u >> (seq & 15u)) & 1u) != 0;
	char start[44];
	std::snprintf(start, sizeof(start), "D25Issue %u %c", seq, detail ? 'B' : 'A');
	ATrace_beginSection(start);
	ATrace_endSection();
	record(0);
}

static void end() {
	if (rd) {
		record(15);
		rd = nullptr;
		detail = false;
	}
}
} // namespace D25Sample
#endif

void RenderingServerDefault::_draw(bool p_swap_buffers, double frame_step) {
	if (RenderingDevice *device = RenderingDevice::get_singleton()) {
		if (device->has_pending_production_frame_maintenance()) {
			GDExtensionDeviceExit::Registry::get_singleton().try_complete_pending_production_frame_maintenance(*device);
		}
		if (device->has_pending_production_frame_maintenance()) {
			// Only the original FIFO owner may spend its bounded continuation.
			// Keep renderer state and drawn callbacks pending until that owner
			// returns the frame; a real issue/wait error keeps its existing path.
			redraw_request();
			return;
		}
		if (device->is_main_instance) {
			// Unify pre-draw readiness across all resumable transient states
			// (ordinary disposal continuation, closed qualification graph, pending
			// ordinary frame advance) before entering begin_frame() / draw_viewports().
			const Error ready_error = device->ensure_ordinary_draw_ready();
			if (ready_error != OK) {
				redraw_request();
				if (ready_error == ERR_BUSY && device->frame_issue_error.load() == OK &&
						device->frame_wait_error.load() == OK && !device->frame_wait_native_code_valid.load()) {
					return; // Transient contention retains callbacks and redraw demand.
				}
				ERR_FAIL_MSG(vformat("Failed to resume pending rendering frame: error=%d issue=%d wait=%d native_code_valid=%d native_code=%d.",
						int(ready_error), int(device->frame_issue_error.load()), int(device->frame_wait_error.load()),
						int(device->frame_wait_native_code_valid.load()), device->frame_wait_native_code.load()));
			}
		}
	}
	GodotProfileZoneGroupedFirst(_profile_zone, "rasterizer->begin_frame");
	RSG::rasterizer->begin_frame(frame_step);

	TIMESTAMP_BEGIN()

	uint64_t time_usec = OS::get_singleton()->get_ticks_usec();

#if defined(__ANDROID__)
	D25Sample::begin(RSG::utilities->capturing_timestamps);
#endif
	RENDER_TIMESTAMP("Prepare Render Frame");

#ifndef XR_DISABLED
	GodotProfileZoneGrouped(_profile_zone, "xr_server->pre_render");
	XRServer *xr_server = XRServer::get_singleton();
	if (xr_server != nullptr) {
		// Let XR server know we're about to render a frame.
		xr_server->pre_render();
	}
#endif // XR_DISABLED

	GodotProfileZoneGrouped(_profile_zone, "scene->update");
	RSG::scene->update(); //update scenes stuff before updating instances
	GodotProfileZoneGrouped(_profile_zone, "canvas->update");
	RSG::canvas->update();
#if defined(TESTS_ENABLED) && defined(MODULE_SKINNED_MESH_CAPTURE_TESTS_ENABLED)
	RenderCaptureTestHooks::observe_phase(RSG::rasterizer->get_frame_number(), false);
#endif

	if (RenderingDevice *device = RenderingDevice::get_singleton()) {
		GDExtensionDeviceExit::Registry::get_singleton().scene_phase_dispatch(*device);
	}
	frame_setup_time = double(OS::get_singleton()->get_ticks_usec() - time_usec) / 1000.0;

	GodotProfileZoneGrouped(_profile_zone, "particles_storage->update_particles");
	RSG::particles_storage->update_particles(); //need to be done after instances are updated (colliders and particle transforms), and colliders are rendered

	GodotProfileZoneGrouped(_profile_zone, "scene->render_probes");
	RSG::scene->render_probes();

#if defined(__ANDROID__)
	D25Sample::boundary(1);
#endif
	GodotProfileZoneGrouped(_profile_zone, "viewport->draw_viewports");
	RSG::viewport->draw_viewports(p_swap_buffers);
	// Deliver retained camera sources only after every viewport render stack has
	// returned. A protected extension entry may close its original viewport.
	RSG::viewport->drain_camera_source_observers();

	GodotProfileZoneGrouped(_profile_zone, "canvas_render->update");
	RSG::canvas_render->update();
#if defined(TESTS_ENABLED) && defined(MODULE_SKINNED_MESH_CAPTURE_TESTS_ENABLED)
	RenderCaptureTestHooks::observe_phase(RSG::rasterizer->get_frame_number(), true);
	// Cleanup is independent of evidence admission, poison and event bounds.
	RenderCaptureTestHooks::retirement_pump();
#endif

#if defined(__ANDROID__)
	D25Sample::end();
#endif
	GodotProfileZoneGrouped(_profile_zone, "rasterizer->end_frame");
	RSG::rasterizer->end_frame(p_swap_buffers);

#ifndef XR_DISABLED
	if (xr_server != nullptr) {
		GodotProfileZone("xr_server->end_frame");
		// let our XR server know we're done so we can get our frame timing
		xr_server->end_frame();
	}
#endif // XR_DISABLED

	GodotProfileZoneGrouped(_profile_zone, "update_visibility_notifiers");
	RSG::canvas->update_visibility_notifiers();
	RSG::scene->update_visibility_notifiers();

	GodotProfileZoneGrouped(_profile_zone, "post_draw_steps");
	if (create_thread) {
		callable_mp(this, &RenderingServerDefault::_run_post_draw_steps).call_deferred();
	} else {
		_run_post_draw_steps();
	}

	if (RSG::utilities->get_captured_timestamps_count()) {
		GodotProfileZoneGrouped(_profile_zone, "frame_profile");
		Vector<RenderingServerTypes::FrameProfileArea> new_profile;
		if (RSG::utilities->capturing_timestamps) {
			new_profile.resize(RSG::utilities->get_captured_timestamps_count());
		}

		uint64_t base_cpu = RSG::utilities->get_captured_timestamp_cpu_time(0);
		uint64_t base_gpu = RSG::utilities->get_captured_timestamp_gpu_time(0);
		for (uint32_t i = 0; i < RSG::utilities->get_captured_timestamps_count(); i++) {
			uint64_t time_cpu = RSG::utilities->get_captured_timestamp_cpu_time(i);
			uint64_t time_gpu = RSG::utilities->get_captured_timestamp_gpu_time(i);

			String name = RSG::utilities->get_captured_timestamp_name(i);

			if (name.begins_with("vp_")) {
				RSG::viewport->handle_timestamp(name, time_cpu, time_gpu);
			}

			if (RSG::utilities->capturing_timestamps) {
				new_profile.write[i].gpu_msec = double((time_gpu - base_gpu) / 1000) / 1000.0;
				new_profile.write[i].cpu_msec = double(time_cpu - base_cpu) / 1000.0;
				new_profile.write[i].name = RSG::utilities->get_captured_timestamp_name(i);
			}
		}

		frame_profile = new_profile;
	}

	frame_profile_frame = RSG::utilities->get_captured_timestamps_frame();

	if (print_gpu_profile) {
		GodotProfileZoneGrouped(_profile_zone, "gpu_profile");
		if (print_frame_profile_ticks_from == 0) {
			print_frame_profile_ticks_from = OS::get_singleton()->get_ticks_usec();
		}
		double total_time = 0.0;

		for (int i = 0; i < frame_profile.size() - 1; i++) {
			String name = frame_profile[i].name;
			if (name[0] == '<' || name[0] == '>') {
				continue;
			}

			double time = frame_profile[i + 1].gpu_msec - frame_profile[i].gpu_msec;

			if (print_gpu_profile_task_time.has(name)) {
				print_gpu_profile_task_time[name] += time;
			} else {
				print_gpu_profile_task_time[name] = time;
			}
		}

		if (frame_profile.size()) {
			total_time = frame_profile[frame_profile.size() - 1].gpu_msec;
		}

		uint64_t ticks_elapsed = OS::get_singleton()->get_ticks_usec() - print_frame_profile_ticks_from;
		print_frame_profile_frame_count++;
		if (ticks_elapsed > 1000000) {
			print_line("GPU PROFILE (total " + rtos(total_time) + "ms): ");

			float print_threshold = 0.01;
			for (const KeyValue<String, float> &E : print_gpu_profile_task_time) {
				double time = E.value / double(print_frame_profile_frame_count);
				if (time > print_threshold) {
					print_line("\t-" + E.key + ": " + rtos(time) + "ms");
				}
			}
			print_gpu_profile_task_time.clear();
			print_frame_profile_ticks_from = OS::get_singleton()->get_ticks_usec();
			print_frame_profile_frame_count = 0;
		}
	}

	GodotProfileZoneGrouped(_profile_zone, "memory_info");
	RSG::utilities->update_memory_info();
}

void RenderingServerDefault::_run_post_draw_steps() {
	while (frame_drawn_callbacks.front()) {
		Callable c = frame_drawn_callbacks.front()->get();
		Variant result;
		Callable::CallError ce;
		c.callp(nullptr, 0, result, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			String err = Variant::get_callable_error_text(c, nullptr, 0, ce);
			ERR_PRINT("Error calling frame drawn function: " + err);
		}

		frame_drawn_callbacks.pop_front();
	}

	emit_signal(SNAME("frame_post_draw"));
}

double RenderingServerDefault::get_frame_setup_time_cpu() const {
	return frame_setup_time;
}

bool RenderingServerDefault::has_changed() const {
	return changes > 0;
}

void RenderingServerDefault::_init() {
	RSG::threaded = create_thread;

	RSG::canvas = memnew(RendererCanvasCull);
	RSG::viewport = memnew(RendererViewport);
	RendererSceneCull *sr = memnew(RendererSceneCull);
	RSG::camera_attributes = memnew(RendererCameraAttributes);
	RSG::scene = sr;
	RSG::rasterizer = RendererCompositor::create();
	RSG::utilities = RSG::rasterizer->get_utilities();
	RSG::rasterizer->initialize();
	RSG::light_storage = RSG::rasterizer->get_light_storage();
	RSG::material_storage = RSG::rasterizer->get_material_storage();
	RSG::mesh_storage = RSG::rasterizer->get_mesh_storage();
	RSG::particles_storage = RSG::rasterizer->get_particles_storage();
	RSG::texture_storage = RSG::rasterizer->get_texture_storage();
	RSG::gi = RSG::rasterizer->get_gi();
	RSG::fog = RSG::rasterizer->get_fog();
	RSG::canvas_render = RSG::rasterizer->get_canvas();
	sr->set_scene_render(RSG::rasterizer->get_scene());
}

void RenderingServerDefault::_finish() {
	if (test_cube.is_valid()) {
		free_rid(test_cube);
	}

	RSG::canvas->finalize();
	memdelete(RSG::canvas);
	RSG::rasterizer->finalize();
	memdelete(RSG::viewport);
	memdelete(RSG::rasterizer);
	memdelete(RSG::scene);
	memdelete(RSG::camera_attributes);
	if (create_thread) {
		// Complete native disposal on the assigned rendering thread before main destroys the Object.
		RenderingDevice *rd = RenderingDevice::get_singleton();
		if (rd && rd->is_main_instance) {
			rd->_finalize_on_rendering_server_thread();
		}
	}
}

void RenderingServerDefault::init() {
	if (create_thread) {
		print_verbose("RenderingServerWrapMT: Starting render thread");
		DisplayServer::get_singleton()->release_rendering_thread();
		WorkerThreadPool::TaskID tid = WorkerThreadPool::get_singleton()->add_task(callable_mp(this, &RenderingServerDefault::_thread_loop), true, "Rendering Server pump task", true);
		command_queue.set_pump_task_id(tid);
		command_queue.push(this, &RenderingServerDefault::_assign_mt_ids, tid);
		command_queue.push_and_sync(this, &RenderingServerDefault::_init);
		DEV_ASSERT(server_task_id == tid);
	} else {
		server_thread = Thread::MAIN_ID;
		_init();
	}
	GDExtensionDeviceExit::Registry::get_singleton().service_started(1u << 5);
}

void RenderingServerDefault::finish() {
	GDExtensionDeviceExit::require_close_success(GDExtensionDeviceExit::Registry::get_singleton().service_stopping(1u << 5), GDExtensionDeviceExit::CloseRoute::LAST_REF);
	if (create_thread) {
		command_queue.push(this, &RenderingServerDefault::_finish);
		command_queue.push(this, &RenderingServerDefault::_thread_exit);
		if (server_task_id != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(server_task_id);
			server_task_id = WorkerThreadPool::INVALID_TASK_ID;
		}
		server_thread = Thread::MAIN_ID;
	} else {
		_finish();
	}
}

/* STATUS INFORMATION */

uint64_t RenderingServerDefault::get_rendering_info(RSE::RenderingInfo p_info) {
	if (p_info == RSE::RENDERING_INFO_TOTAL_OBJECTS_IN_FRAME) {
		return RSG::viewport->get_total_objects_drawn();
	} else if (p_info == RSE::RENDERING_INFO_TOTAL_PRIMITIVES_IN_FRAME) {
		return RSG::viewport->get_total_primitives_drawn();
	} else if (p_info == RSE::RENDERING_INFO_TOTAL_DRAW_CALLS_IN_FRAME) {
		return RSG::viewport->get_total_draw_calls_used();
	} else if (p_info == RSE::RENDERING_INFO_PIPELINE_COMPILATIONS_CANVAS) {
		return RSG::canvas_render->get_pipeline_compilations(RSE::PIPELINE_SOURCE_CANVAS);
	} else if (p_info == RSE::RENDERING_INFO_PIPELINE_COMPILATIONS_MESH) {
		return RSG::canvas_render->get_pipeline_compilations(RSE::PIPELINE_SOURCE_MESH) + RSG::scene->get_pipeline_compilations(RSE::PIPELINE_SOURCE_MESH);
	} else if (p_info == RSE::RENDERING_INFO_PIPELINE_COMPILATIONS_SURFACE) {
		return RSG::scene->get_pipeline_compilations(RSE::PIPELINE_SOURCE_SURFACE);
	} else if (p_info == RSE::RENDERING_INFO_PIPELINE_COMPILATIONS_DRAW) {
		return RSG::canvas_render->get_pipeline_compilations(RSE::PIPELINE_SOURCE_DRAW) + RSG::scene->get_pipeline_compilations(RSE::PIPELINE_SOURCE_DRAW);
	} else if (p_info == RSE::RENDERING_INFO_PIPELINE_COMPILATIONS_SPECIALIZATION) {
		return RSG::canvas_render->get_pipeline_compilations(RSE::PIPELINE_SOURCE_SPECIALIZATION) + RSG::scene->get_pipeline_compilations(RSE::PIPELINE_SOURCE_SPECIALIZATION);
	}
	return RSG::utilities->get_rendering_info(p_info);
}

RenderingDeviceEnums::DeviceType RenderingServerDefault::get_video_adapter_type() const {
	return RSG::utilities->get_video_adapter_type();
}

void RenderingServerDefault::set_frame_profiling_enabled(bool p_enable) {
	RSG::utilities->capturing_timestamps = p_enable;
}

uint64_t RenderingServerDefault::get_frame_profile_frame() {
	return frame_profile_frame;
}

Vector<RenderingServerTypes::FrameProfileArea> RenderingServerDefault::get_frame_profile() {
	return frame_profile;
}

/* TESTING */

Color RenderingServerDefault::get_default_clear_color() {
	return RSG::texture_storage->get_default_clear_color();
}

void RenderingServerDefault::set_default_clear_color(const Color &p_color) {
	RSG::texture_storage->set_default_clear_color(p_color);
}

#ifndef DISABLE_DEPRECATED
bool RenderingServerDefault::has_feature(RSE::Features p_feature) const {
	return false;
}
#endif

void RenderingServerDefault::sdfgi_set_debug_probe_select(const Vector3 &p_position, const Vector3 &p_dir) {
	RSG::scene->sdfgi_set_debug_probe_select(p_position, p_dir);
}

void RenderingServerDefault::set_print_gpu_profile(bool p_enable) {
	RSG::utilities->capturing_timestamps = p_enable;
	print_gpu_profile = p_enable;
}

RID RenderingServerDefault::get_test_cube() {
	if (!test_cube.is_valid()) {
		test_cube = _make_test_cube();
	}
	return test_cube;
}

bool RenderingServerDefault::has_os_feature(const String &p_feature) const {
	if (RSG::utilities) {
		return RSG::utilities->has_os_feature(p_feature);
	} else {
		return false;
	}
}

void RenderingServerDefault::set_debug_generate_wireframes(bool p_generate) {
	RSG::utilities->set_debug_generate_wireframes(p_generate);
}

bool RenderingServerDefault::is_low_end() const {
	return RendererCompositor::is_low_end();
}

Size2i RenderingServerDefault::get_maximum_viewport_size() const {
	if (RSG::utilities) {
		return RSG::utilities->get_maximum_viewport_size();
	} else {
		return Size2i();
	}
}

void RenderingServerDefault::_assign_mt_ids(WorkerThreadPool::TaskID p_pump_task_id) {
	server_thread = Thread::get_caller_id();
	server_task_id = p_pump_task_id;

	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd) {
		// This is needed because the main RD is created on the main thread.
		rd->make_current();
	}
}

void RenderingServerDefault::_thread_exit() {
	exit = true;
}

#if defined(__APPLE__)
extern "C" {
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *p_pool);
}
struct ScopedAppleAutoreleasePool {
	void *pool = nullptr;
	ScopedAppleAutoreleasePool() : pool(objc_autoreleasePoolPush()) {}
	~ScopedAppleAutoreleasePool() { objc_autoreleasePoolPop(pool); }
};
#endif

void RenderingServerDefault::_thread_loop() {
	DisplayServer::get_singleton()->gl_window_make_current(DisplayServerEnums::MAIN_WINDOW_ID); // Move GL to this thread.

	while (!exit) {
		WorkerThreadPool::get_singleton()->yield();
#if defined(__APPLE__)
		ScopedAppleAutoreleasePool autorelease_pool;
#endif
		command_queue.flush_all();
	}

	DisplayServer::get_singleton()->release_rendering_thread();
}

/* INTERPOLATION */

void RenderingServerDefault::set_physics_interpolation_enabled(bool p_enabled) {
	RSG::canvas->set_physics_interpolation_enabled(p_enabled);
	RSG::scene->set_physics_interpolation_enabled(p_enabled);
}

/* EVENT QUEUING */

void RenderingServerDefault::sync() {
	if (create_thread) {
		if (RenderingDevice::get_singleton()) {
			command_queue.push(RenderingDevice::get_singleton(), &RenderingDevice::pump_qualification_frame_if_idle);
		}
		command_queue.sync();
	} else {
		command_queue.flush_all(); // Flush all pending from other threads.
		if (RenderingDevice::get_singleton()) {
			RenderingDevice::get_singleton()->pump_qualification_frame_if_idle();
		}
	}
}

void RenderingServerDefault::flush_command_queue_only() {
	if (create_thread) {
		if (Thread::get_caller_id() == server_thread) {
			command_queue.flush_if_pending();
		} else {
			command_queue.sync();
		}
	} else {
		command_queue.flush_if_pending();
	}
}

void RenderingServerDefault::poll_completed_production_frames_nonblocking() {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		return;
	}
	rd->poll_wave_completions_nonblocking();
	if (!GDExtensionDeviceExit::Registry::get_singleton().has_active_production_requests(rd)) {
		return;
	}
	if (create_thread) {
		if (Thread::get_caller_id() == server_thread) {
			command_queue.flush_if_pending();
			rd->poll_completed_production_frames_nonblocking();
		} else {
			command_queue.push(rd, &RenderingDevice::poll_completed_production_frames_nonblocking);
			command_queue.sync();
		}
	} else {
		command_queue.flush_if_pending();
		rd->poll_completed_production_frames_nonblocking();
	}
}

void RenderingServerDefault::pump_production_compute_frame(uint64_t p_wait_budget_usec) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		return;
	}
	if (create_thread) {
		command_queue.push(rd, &RenderingDevice::pump_production_compute_frame_rt, p_wait_budget_usec);
		command_queue.sync();
	} else {
		command_queue.flush_all();
		rd->pump_production_compute_frame_rt(p_wait_budget_usec);
	}
}

namespace GDExtensionDeviceExit {
int32_t ange_poll_completed_production_frames_v1() {
	RenderingServerDefault *rs_default = Object::cast_to<RenderingServerDefault>(RenderingServer::get_singleton());
	if (!rs_default) {
		return int32_t(ERR_UNAVAILABLE);
	}
	rs_default->poll_completed_production_frames_nonblocking();
	return int32_t(OK);
}
int32_t ange_flush_command_queue_v1() {
	RenderingServerDefault *rs_default = Object::cast_to<RenderingServerDefault>(RenderingServer::get_singleton());
	if (!rs_default) {
		return int32_t(ERR_UNAVAILABLE);
	}
	rs_default->flush_command_queue_only();
	return int32_t(OK);
}
int32_t ange_pump_compute_frame_v1(uint64_t p_wait_budget_usec) {
	RenderingServerDefault *rs_default = Object::cast_to<RenderingServerDefault>(RenderingServer::get_singleton());
	if (!rs_default) {
		return int32_t(ERR_UNAVAILABLE);
	}
	rs_default->pump_production_compute_frame(p_wait_budget_usec);
	return int32_t(OK);
}
} // namespace GDExtensionDeviceExit

void RenderingServerDefault::wait_submitted_frames_for_capture() {
	if (create_thread) {
		if (RenderingDevice::get_singleton()) {
			command_queue.push(RenderingDevice::get_singleton(), &RenderingDevice::wait_submitted_frames_for_capture);
		}
		command_queue.sync();
	} else {
		command_queue.flush_all();
		if (RenderingDevice::get_singleton()) {
			RenderingDevice::get_singleton()->wait_submitted_frames_for_capture();
		}
	}
}

void RenderingServerDefault::draw(bool p_present, double frame_step) {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "Manually triggering the draw function from the RenderingServer can only be done on the main thread. Call this function from the main thread or use call_deferred().");
	_update_particles_screen_refresh_rate();
	// Flush pending production simulation compute + readback work to the GPU BEFORE
	// emitting frame_pre_draw (which encodes particle export/fast-refresh on CPU),
	// so simulation compute executes on Metal in parallel with frame_pre_draw + 3D draw
	// and does not inflate the simulation readback fence with export passes.
	if (!create_thread) {
		if (RenderingDevice *rd = RenderingDevice::get_singleton()) {
			if (rd->is_main_instance && !rd->has_pending_production_frame_maintenance()) {
				(void)rd->ensure_ordinary_draw_ready();
			}
		}
		// Track 3A-2: Pre-create 3D render_buffers for active 3D viewports before
		// frame_pre_draw so Frame-0 direct camera injection does not invalidate
		// presentation_key mid-frame via _configure_3d_render_buffers().
		if (RSG::viewport) {
			command_queue.flush_all();
			RSG::viewport->ensure_active_3d_viewport_render_buffers();
		}
	} else if (RSG::viewport) {
		command_queue.push(RSG::viewport, &RendererViewport::ensure_active_3d_viewport_render_buffers);
	}
	// Needs to be done before changes is reset to 0, to not force the editor to redraw.
	{
		RendererViewport::FramePreDrawScope frame_pre_draw_scope(RSG::viewport);
		RS::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
	}
	changes = 0;
	if (create_thread) {
		command_queue.push(this, &RenderingServerDefault::_draw, p_present, frame_step);
	} else {
		// Match threaded FIFO ordering: flush any RT controls (e.g. staged camera output
		// RECORD subscriptions) queued during frame_pre_draw before _draw() captures cameras.
		command_queue.flush_all();
		_draw(p_present, frame_step);
	}
}

void RenderingServerDefault::_update_particles_screen_refresh_rate() {
	const uint64_t now_usec = OS::get_singleton()->get_ticks_usec();
	if (particles_refresh_rate_initialized && now_usec - particles_refresh_rate_last_update_usec < 1000000) {
		return;
	}

	float refresh_rate = 60.0f;
	if (DisplayServer *display_server = DisplayServer::get_singleton()) {
		refresh_rate = display_server->screen_get_refresh_rate(DisplayServerEnums::SCREEN_OF_MAIN_WINDOW);
	}
	if (!Math::is_finite(refresh_rate) || refresh_rate < 1.0f || refresh_rate > 1000.0f) {
		refresh_rate = 60.0f;
	}

	const bool refresh_rate_changed = !particles_refresh_rate_initialized || !Math::is_equal_approx(particles_screen_refresh_rate, refresh_rate);
	particles_refresh_rate_initialized = true;
	particles_screen_refresh_rate = refresh_rate;
	particles_refresh_rate_last_update_usec = now_usec;
	if (!refresh_rate_changed) {
		return;
	}
	if (create_thread) {
		command_queue.push(RSG::particles_storage, &RendererParticlesStorage::particles_set_screen_refresh_rate, refresh_rate);
	} else {
		RSG::particles_storage->particles_set_screen_refresh_rate(refresh_rate);
	}
}

void RenderingServerDefault::tick() {
	RSG::canvas->tick();
	RSG::scene->tick();
}

void RenderingServerDefault::pre_draw(bool p_will_draw) {
	RSG::scene->pre_draw(p_will_draw);
}

void RenderingServerDefault::_call_on_render_thread(const Callable &p_callable) {
	p_callable.call();
}

RenderingServerDefault::RenderingServerDefault(bool p_create_thread) {
	RenderingServer::init();

	create_thread = p_create_thread;
}

RenderingServerDefault::~RenderingServerDefault() {
}

void RenderingServerDefault::_qualification_rt_dispatch(uint64_t bridge, uint64_t serial) {
	GDExtensionDeviceExit::Registry::get_singleton().qualification_rt_dispatch(bridge, serial);
}
bool RenderingServerDefault::_try_qualification_rt_dispatch(uint64_t bridge, uint64_t serial) {
	if (Thread::get_caller_id() == server_thread) {
		_qualification_rt_dispatch(bridge, serial);
		return true;
	}
	return command_queue.try_push_bounded(65536, this, &RenderingServerDefault::_qualification_rt_dispatch, bridge, serial);
}
void RenderingServerDefault::_qualification_service(uint64_t bridge, uint64_t child, uint32_t kind, uint32_t passes, uint32_t micros) {
	GDExtensionDeviceExit::Registry::get_singleton().qualification_service(bridge, child, kind, passes, micros);
}
bool RenderingServerDefault::_try_qualification_service(uint64_t bridge, uint64_t child, uint32_t kind, uint32_t passes, uint32_t micros) {
	if (Thread::get_caller_id() == server_thread) {
		_qualification_service(bridge, child, kind, passes, micros);
		return true;
	}
	return command_queue.try_push_bounded(65536, this, &RenderingServerDefault::_qualification_service, bridge, child, kind, passes, micros);
}

void RenderingServerDefault::_production_control_dispatch(uint64_t registry, uint64_t attachment, uint64_t request, uint64_t control) {
	GDExtensionDeviceExit::Registry::get_singleton().production_control_dispatch(registry, attachment, request, control);
}
bool RenderingServerDefault::_try_production_control_dispatch(uint64_t registry, uint64_t attachment, uint64_t request, uint64_t control) {
	// Always join the original FIFO, including a call already on the RT.
	// A single attempt cannot requeue itself while flush_all is consuming it.
	return command_queue.try_push_bounded(65536, this, &RenderingServerDefault::_production_control_dispatch, registry, attachment, request, control);
}
void RenderingServerDefault::_production_persistent_sets_drain(uint64_t registry, uint64_t attachment) {
	GDExtensionDeviceExit::Registry::get_singleton().production_persistent_sets_close_drain_rt(registry, attachment);
}
bool RenderingServerDefault::_try_production_persistent_sets_drain(uint64_t registry, uint64_t attachment) {
	return command_queue.try_push_bounded(65536, this, &RenderingServerDefault::_production_persistent_sets_drain, registry, attachment);
}
