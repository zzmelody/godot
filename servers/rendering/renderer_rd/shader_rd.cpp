/**************************************************************************/
/*  shader_rd.cpp                                                         */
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

#include "core/profiling/qa_pipeline_interval.h"
#include "shader_rd.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/compression.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/string/string_builder.h"
#include "core/version.h"
#include "servers/rendering/shader_include_db.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>

#if defined(UNIX_ENABLED) || defined(__APPLE__) || defined(ANDROID_ENABLED)
#include <sys/time.h>
#endif

#if defined(MACOS_ENABLED)
#include <malloc/malloc.h>

#include <atomic>
#endif

#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
#include <condition_variable>
#include <mutex>
#endif

#if defined(ANDROID_ENABLED)
#include <dlfcn.h>
#include <malloc.h>

#include <atomic>
#endif

#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
namespace {

struct MobileShaderCompileGate {
	std::mutex mutex;
	std::condition_variable cv;
	int active = 0;

	static int max_concurrent() {
#if defined(IOS_ENABLED)
		return 1;
#else
		return 2;
#endif
	}

	void acquire() {
		std::unique_lock<std::mutex> lock(mutex);
		const int cap = max_concurrent();
		cv.wait(lock, [&]() { return active < cap; });
		++active;
	}

	void release() {
		{
			std::lock_guard<std::mutex> lock(mutex);
			--active;
		}
		cv.notify_one();
	}
};

struct MobileShaderCompileGuard {
	MobileShaderCompileGate *gate = nullptr;
	explicit MobileShaderCompileGuard(MobileShaderCompileGate *p_gate) :
			gate(p_gate) {
		if (gate) {
			gate->acquire();
		}
	}
	~MobileShaderCompileGuard() {
		if (gate) {
			gate->release();
		}
	}
	MobileShaderCompileGuard(const MobileShaderCompileGuard &) = delete;
	MobileShaderCompileGuard &operator=(const MobileShaderCompileGuard &) = delete;
};

static MobileShaderCompileGate &get_mobile_shader_compile_gate() {
	static MobileShaderCompileGate gate;
	return gate;
}

#if defined(ANDROID_ENABLED)
static void _android_shader_purge_scudo() {
	using MalloptFn = int (*)(int, int);
	static MalloptFn s_mallopt = reinterpret_cast<MalloptFn>(dlsym(RTLD_DEFAULT, "mallopt"));
	if (s_mallopt) {
#ifdef M_PURGE_ALL
		constexpr int kPurgeAll = M_PURGE_ALL;
#else
		constexpr int kPurgeAll = -104; // M_PURGE_ALL (Android 14+ Scudo)
#endif
#ifdef M_PURGE
		constexpr int kPurge = M_PURGE;
#else
		constexpr int kPurge = -101; // M_PURGE (Android 8+ Bionic)
#endif
		if (s_mallopt(kPurgeAll, 0) == 0) {
			s_mallopt(kPurge, 0);
		}
	}
}

static void _android_maybe_purge_shader_heap() {
	// Skip Scudo M_PURGE_ALL once live frames are actively presenting;
	// M_PURGE_ALL locks global allocator arenas and stalls the live RenderThread.
	Engine *engine = Engine::get_singleton();
	if (engine != nullptr && engine->get_frames_drawn() > 2u) {
		return;
	}
	static std::atomic<uint32_t> s_cold_compile_counter{ 0 };
	if ((s_cold_compile_counter.fetch_add(1u, std::memory_order_relaxed) & 7u) != 7u) {
		return;
	}
	RenderingDeviceDriver::scudo_purge_register_callback(&_android_shader_purge_scudo);
	if (!RenderingDeviceDriver::scudo_purge_defer_record_if_active()) {
		_android_shader_purge_scudo();
	}
}
#endif

} // namespace
#endif

#define ENABLE_SHADER_CACHE 1

void ShaderRD::_add_stage(const char *p_code, StageType p_stage_type) {
	Vector<String> lines = String(p_code).split("\n");

	String text;

	int line_count = lines.size();
	for (int i = 0; i < line_count; i++) {
		const String &l = lines[i];
		bool push_chunk = false;

		StageTemplate::Chunk chunk;

		if (l.begins_with("#VERSION_DEFINES")) {
			chunk.type = StageTemplate::Chunk::TYPE_VERSION_DEFINES;
			push_chunk = true;
		} else if (l.begins_with("#GLOBALS")) {
			switch (p_stage_type) {
				case STAGE_TYPE_VERTEX:
					chunk.type = StageTemplate::Chunk::TYPE_VERTEX_GLOBALS;
					break;
				case STAGE_TYPE_FRAGMENT:
					chunk.type = StageTemplate::Chunk::TYPE_FRAGMENT_GLOBALS;
					break;
				case STAGE_TYPE_COMPUTE:
					chunk.type = StageTemplate::Chunk::TYPE_COMPUTE_GLOBALS;
					break;
				case STAGE_TYPE_RAYGEN:
					chunk.type = StageTemplate::Chunk::TYPE_RAYGEN_GLOBALS;
					break;
				case STAGE_TYPE_ANY_HIT:
					chunk.type = StageTemplate::Chunk::TYPE_ANY_HIT_GLOBALS;
					break;
				case STAGE_TYPE_CLOSEST_HIT:
					chunk.type = StageTemplate::Chunk::TYPE_CLOSEST_HIT_GLOBALS;
					break;
				case STAGE_TYPE_MISS:
					chunk.type = StageTemplate::Chunk::TYPE_MISS_GLOBALS;
					break;
				case STAGE_TYPE_INTERSECTION:
					chunk.type = StageTemplate::Chunk::TYPE_INTERSECTION_GLOBALS;
					break;
				default: {
				}
			}

			push_chunk = true;
		} else if (l.begins_with("#MATERIAL_UNIFORMS")) {
			chunk.type = StageTemplate::Chunk::TYPE_MATERIAL_UNIFORMS;
			push_chunk = true;
		} else if (l.begins_with("#CODE")) {
			chunk.type = StageTemplate::Chunk::TYPE_CODE;
			push_chunk = true;
			chunk.code = l.replace_first("#CODE", String()).remove_char(':').strip_edges().to_upper();
		} else if (l.begins_with("#include ")) {
			String include_file = l.replace("#include ", "").strip_edges();
			if (include_file[0] == '"') {
				int end_pos = include_file.find_char('"', 1);
				if (end_pos >= 0) {
					include_file = include_file.substr(1, end_pos - 1);

					String include_code = ShaderIncludeDB::get_built_in_include_file(include_file);
					if (!include_code.is_empty()) {
						// Add these lines into our parse list so we parse them as well.
						Vector<String> include_lines = include_code.split("\n");

						for (int j = include_lines.size() - 1; j >= 0; j--) {
							lines.insert(i + 1, include_lines[j]);
						}

						line_count = lines.size();
					} else {
						// Add it in as is.
						text += l + "\n";
					}
				} else {
					// Add it in as is.
					text += l + "\n";
				}
			} else {
				// Add it in as is.
				text += l + "\n";
			}
		} else {
			text += l + "\n";
		}

		if (push_chunk) {
			if (!text.is_empty()) {
				StageTemplate::Chunk text_chunk;
				text_chunk.type = StageTemplate::Chunk::TYPE_TEXT;
				text_chunk.text = text.utf8();
				stage_templates[p_stage_type].chunks.push_back(text_chunk);
				text = String();
			}
			stage_templates[p_stage_type].chunks.push_back(chunk);
		}
	}

	if (!text.is_empty()) {
		StageTemplate::Chunk text_chunk;
		text_chunk.type = StageTemplate::Chunk::TYPE_TEXT;
		text_chunk.text = text.utf8();
		stage_templates[p_stage_type].chunks.push_back(text_chunk);
		text = String();
	}
}

CharString ShaderRD::_decompress_code(const uint8_t *p_compressed, int p_compressed_size, int p_size) {
	CharString code;
	code.resize_uninitialized(p_size);
	const int64_t ret = Compression::decompress((uint8_t *)code.ptrw(), p_size, p_compressed, p_compressed_size, Compression::MODE_DEFLATE);
	ERR_FAIL_COND_V_MSG(ret != p_size, CharString(), "Embedded shader code is corrupt.");
	return code;
}

void ShaderRD::setup(const char *p_vertex_code, const char *p_fragment_code, const char *p_compute_code, const char *p_name) {
	name = p_name;

	if (p_compute_code) {
		_add_stage(p_compute_code, STAGE_TYPE_COMPUTE);
		pipeline_type = RD::PIPELINE_TYPE_COMPUTE;
	} else {
		pipeline_type = RD::PIPELINE_TYPE_RASTERIZATION;
		if (p_vertex_code) {
			_add_stage(p_vertex_code, STAGE_TYPE_VERTEX);
		}
		if (p_fragment_code) {
			_add_stage(p_fragment_code, STAGE_TYPE_FRAGMENT);
		}
	}

	StringBuilder tohash;
	tohash.append("[GodotVersionNumber]");
	tohash.append(GODOT_VERSION_NUMBER);
	tohash.append("[GodotVersionHash]");
	tohash.append(GODOT_VERSION_HASH);
	tohash.append("[Vertex]");
	tohash.append(p_vertex_code ? p_vertex_code : "");
	tohash.append("[Fragment]");
	tohash.append(p_fragment_code ? p_fragment_code : "");
	tohash.append("[Compute]");
	tohash.append(p_compute_code ? p_compute_code : "");
	tohash.append("[DebugInfo]");
	tohash.append(Engine::get_singleton()->is_generate_spirv_debug_info_enabled() ? "1" : "0");

	base_sha256 = tohash.as_string().sha256_text();
}

void ShaderRD::setup_raytracing(const char *p_raygen_code, const char *p_any_hit_code, const char *p_closest_hit_code, const char *p_miss_code, const char *p_intersection_code, const char *p_name) {
	name = p_name;

	pipeline_type = RD::PIPELINE_TYPE_RAYTRACING;
	if (p_raygen_code) {
		_add_stage(p_raygen_code, STAGE_TYPE_RAYGEN);
	}
	if (p_any_hit_code) {
		_add_stage(p_any_hit_code, STAGE_TYPE_ANY_HIT);
	}
	if (p_closest_hit_code) {
		_add_stage(p_closest_hit_code, STAGE_TYPE_CLOSEST_HIT);
	}
	if (p_miss_code) {
		_add_stage(p_miss_code, STAGE_TYPE_MISS);
	}
	if (p_intersection_code) {
		_add_stage(p_intersection_code, STAGE_TYPE_INTERSECTION);
	}

	StringBuilder tohash;
	tohash.append("[GodotVersionNumber]");
	tohash.append(GODOT_VERSION_NUMBER);
	tohash.append("[GodotVersionHash]");
	tohash.append(GODOT_VERSION_HASH);
	tohash.append("[Raygen]");
	tohash.append(p_raygen_code ? p_raygen_code : "");
	tohash.append("[AnyHit]");
	tohash.append(p_any_hit_code ? p_any_hit_code : "");
	tohash.append("[ClosestHit]");
	tohash.append(p_closest_hit_code ? p_closest_hit_code : "");
	tohash.append("[Miss]");
	tohash.append(p_miss_code ? p_miss_code : "");
	tohash.append("[Intersection]");
	tohash.append(p_intersection_code ? p_intersection_code : "");
	tohash.append("[DebugInfo]");
	tohash.append(Engine::get_singleton()->is_generate_spirv_debug_info_enabled() ? "1" : "0");

	base_sha256 = tohash.as_string().sha256_text();
}

RID ShaderRD::version_create(bool p_embedded) {
	//initialize() was never called
	ERR_FAIL_COND_V(group_to_variant_map.is_empty(), RID());

	Version version;
	version.dirty = true;
	version.valid = false;
	version.initialize_needed = true;
	version.embedded = p_embedded;
	version.variants.clear();
	version.variant_data.clear();
	version.variant_compiled.clear();
	version.groups_enabled.clear();

	version.mutex = memnew(Mutex);
	RID rid = version_owner.make_rid(version);
	{
		MutexLock lock(versions_mutex);
		version_mutexes.insert(rid, version.mutex);
	}

	if (p_embedded) {
		MutexLock lock(shader_versions_embedded_set_mutex);
		shader_versions_embedded_set.insert({ this, rid });
	}

	return rid;
}

void ShaderRD::_initialize_version(Version *p_version) {
	_clear_version(p_version);

	p_version->valid = false;
	p_version->dirty = false;

	p_version->variants.resize_initialized(variant_defines.size());
	p_version->variant_data.resize(variant_defines.size());
	p_version->variant_compiled.resize_initialized(variant_defines.size());
	p_version->group_compilation_tasks.resize_initialized(group_enabled.size());
	if (p_version->groups_enabled.size() < group_enabled.size()) {
		p_version->groups_enabled.resize_initialized(group_enabled.size());
	}
	p_version->group_loaded_from_cache.resize_initialized(group_enabled.size());
}

void ShaderRD::_clear_version(Version *p_version) {
	_compile_ensure_finished(p_version);

	// Clear versions if they exist.
	if (!p_version->variants.is_empty()) {
		for (int i = 0; i < variant_defines.size(); i++) {
			if (p_version->variants[i].is_valid()) {
				RD::get_singleton()->free_rid(p_version->variants[i]);
			}
		}

		p_version->variants.clear();
		p_version->variant_data.clear();
		p_version->variant_compiled.clear();
	}
}

void ShaderRD::_build_variant_code(StringBuilder &builder, uint32_t p_variant, const Version *p_version, const StageTemplate &p_template) {
	for (const StageTemplate::Chunk &chunk : p_template.chunks) {
		switch (chunk.type) {
			case StageTemplate::Chunk::TYPE_VERSION_DEFINES: {
				builder.append("\n"); //make sure defines begin at newline
				builder.append(general_defines.get_data());
				builder.append(variant_defines[p_variant].text.get_data());
				for (int j = 0; j < p_version->custom_defines.size(); j++) {
					builder.append(p_version->custom_defines[j].get_data());
				}
				builder.append("\n"); //make sure defines begin at newline
				if (p_version->uniforms.size()) {
					builder.append("#define MATERIAL_UNIFORMS_USED\n");
				}
				for (const KeyValue<StringName, CharString> &E : p_version->code_sections) {
					builder.append(String("#define ") + String(E.key) + "_CODE_USED\n");
				}
				builder.append(String("#define RENDER_DRIVER_") + OS::get_singleton()->get_current_rendering_driver_name().to_upper() + "\n");
				builder.append("#define samplerExternalOES sampler2D\n");
				builder.append("#define textureExternalOES texture2D\n");
			} break;
			case StageTemplate::Chunk::TYPE_MATERIAL_UNIFORMS: {
				builder.append(p_version->uniforms.get_data()); //uniforms (same for vertex and fragment)
			} break;
			case StageTemplate::Chunk::TYPE_VERTEX_GLOBALS: {
				builder.append(p_version->vertex_globals.get_data()); // vertex globals
			} break;
			case StageTemplate::Chunk::TYPE_FRAGMENT_GLOBALS: {
				builder.append(p_version->fragment_globals.get_data()); // fragment globals
			} break;
			case StageTemplate::Chunk::TYPE_COMPUTE_GLOBALS: {
				builder.append(p_version->compute_globals.get_data()); // compute globals
			} break;
			case StageTemplate::Chunk::TYPE_RAYGEN_GLOBALS: {
				builder.append(p_version->raygen_globals.get_data()); // raygen globals
			} break;
			case StageTemplate::Chunk::TYPE_ANY_HIT_GLOBALS: {
				builder.append(p_version->any_hit_globals.get_data()); // any_hit globals
			} break;
			case StageTemplate::Chunk::TYPE_CLOSEST_HIT_GLOBALS: {
				builder.append(p_version->closest_hit_globals.get_data()); // closest_hit globals
			} break;
			case StageTemplate::Chunk::TYPE_MISS_GLOBALS: {
				builder.append(p_version->miss_globals.get_data()); // miss globals
			} break;
			case StageTemplate::Chunk::TYPE_INTERSECTION_GLOBALS: {
				builder.append(p_version->intersection_globals.get_data()); // intersection globals
			} break;
			case StageTemplate::Chunk::TYPE_CODE: {
				if (p_version->code_sections.has(chunk.code)) {
					builder.append(p_version->code_sections[chunk.code].get_data());
				}
			} break;
			case StageTemplate::Chunk::TYPE_TEXT: {
				builder.append(chunk.text.get_data());
			} break;
		}
	}
}

Vector<String> ShaderRD::_build_variant_stage_sources(uint32_t p_variant, CompileData p_data) {
	if (!variants_enabled[p_variant]) {
		return Vector<String>(); // Variant is disabled, return.
	}

	Vector<String> stage_sources;
	stage_sources.resize(RD::SHADER_STAGE_MAX);

	if (pipeline_type == RD::PIPELINE_TYPE_COMPUTE) {
		// Compute stage.
		StringBuilder builder;
		_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_COMPUTE]);
		stage_sources.write[RD::SHADER_STAGE_COMPUTE] = builder.as_string();
	} else if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
		{
			// Raygen stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_RAYGEN]);
			stage_sources.write[RD::SHADER_STAGE_RAYGEN] = builder.as_string();
		}

		{
			// Any hit stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_ANY_HIT]);
			stage_sources.write[RD::SHADER_STAGE_ANY_HIT] = builder.as_string();
		}

		{
			// Closest hit stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_CLOSEST_HIT]);
			stage_sources.write[RD::SHADER_STAGE_CLOSEST_HIT] = builder.as_string();
		}

		{
			// Miss stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_MISS]);
			stage_sources.write[RD::SHADER_STAGE_MISS] = builder.as_string();
		}

		{
			// Intersection stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_INTERSECTION]);
			stage_sources.write[RD::SHADER_STAGE_INTERSECTION] = builder.as_string();
		}
	} else {
		{
			// Vertex stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_VERTEX]);
			stage_sources.write[RD::SHADER_STAGE_VERTEX] = builder.as_string();
		}

		{
			// Fragment stage.
			StringBuilder builder;
			_build_variant_code(builder, p_variant, p_data.version, stage_templates[STAGE_TYPE_FRAGMENT]);
			stage_sources.write[RD::SHADER_STAGE_FRAGMENT] = builder.as_string();
		}
	}

	return stage_sources;
}

void ShaderRD::_compile_variant_impl(uint32_t p_variant, CompileData p_data, bool p_skip_mobile_gate) {
	uint32_t variant = group_to_variant_map[p_data.group][p_variant];
	QA_PIPELINE_SCOPE(qa_variant, "compile/%.68s/%u/%u", name.utf8().get_data(), variant, (unsigned)p_data.group);
	if (!variants_enabled[variant]) {
		return; // Variant is disabled, return.
	}

	{
#if defined(ANDROID_ENABLED) || defined(IOS_ENABLED)
		MobileShaderCompileGuard mobile_compile_guard(p_skip_mobile_gate ? nullptr : &get_mobile_shader_compile_gate());
#else
		(void)p_skip_mobile_gate;
#endif

		Vector<String> variant_stage_sources = _build_variant_stage_sources(variant, p_data);
		const Vector<uint64_t> variant_dynamic_buffers = variant_defines[variant].use_dynamic_buffers ? dynamic_buffers : Vector<uint64_t>();
		Vector<RD::ShaderStageSPIRVData> variant_stages = compile_stages(variant_stage_sources, variant_dynamic_buffers);
		ERR_FAIL_COND(variant_stages.is_empty());

		Vector<uint8_t> shader_data = RD::get_singleton()->shader_compile_binary_from_spirv(variant_stages, name + ":" + itos(variant));
		ERR_FAIL_COND(shader_data.is_empty());

		{
			RID shader = RD::get_singleton()->shader_create_from_bytecode_with_samplers(shader_data, p_data.version->variants[variant], immutable_samplers);
			p_data.version->variants.write[variant] = shader;
			p_data.version->variant_compiled.write[variant] = shader.is_valid() ? 1 : 0;
#if ENABLE_SHADER_CACHE
			if (shader_cache_user_dir_valid && shader.is_valid()) {
				p_data.version->variant_data.write[variant] = shader_data;
			}
#endif
		}
#if defined(MACOS_ENABLED) || defined(IOS_ENABLED) || defined(ANDROID_ENABLED)
		variant_stages.clear();
		variant_stage_sources.clear();
		shader_data.clear();
#endif
	}
#if defined(ANDROID_ENABLED)
	_android_maybe_purge_shader_heap();
#endif
}

void ShaderRD::_compile_variant(uint32_t p_variant, CompileData p_data) {
	_compile_variant_impl(p_variant, p_data, false);
}

Vector<String> ShaderRD::version_build_variant_stage_sources(RID p_version, int p_variant) {
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, Vector<String>());

	if (version->dirty) {
		_initialize_version(version);
	}

	CompileData compile_data;
	compile_data.version = version;
	compile_data.group = variant_to_group[p_variant];
	return _build_variant_stage_sources(p_variant, compile_data);
}

RenderingServerTypes::ShaderNativeSourceCode ShaderRD::version_get_native_source_code(RID p_version) {
	Version *version = version_owner.get_or_null(p_version);
	RenderingServerTypes::ShaderNativeSourceCode source_code;
	ERR_FAIL_NULL_V(version, source_code);

	MutexLock lock(*version->mutex);

	source_code.versions.resize(variant_defines.size());

	for (int i = 0; i < source_code.versions.size(); i++) {
		if (pipeline_type == RD::PIPELINE_TYPE_RASTERIZATION) {
			// Vertex stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_VERTEX]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "vertex";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}

		if (pipeline_type == RD::PIPELINE_TYPE_RASTERIZATION) {
			// Fragment stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_FRAGMENT]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "fragment";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}

		if (pipeline_type == RD::PIPELINE_TYPE_COMPUTE) {
			// Compute stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_COMPUTE]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "compute";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}

		if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
			// Raygen stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_RAYGEN]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "raygen";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}
		if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
			// Any hit stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_ANY_HIT]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "any_hit";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}
		if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
			// Closest hit stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_CLOSEST_HIT]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "closest_hit";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}
		if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
			// Miss stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_MISS]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "miss";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}
		if (pipeline_type == RD::PIPELINE_TYPE_RAYTRACING) {
			// Intersection stage.

			StringBuilder builder;
			_build_variant_code(builder, i, version, stage_templates[STAGE_TYPE_INTERSECTION]);

			RenderingServerTypes::ShaderNativeSourceCode::Version::Stage stage;
			stage.name = "intersection";
			stage.code = builder.as_string();

			source_code.versions.write[i].stages.push_back(stage);
		}
	}

	return source_code;
}

String ShaderRD::version_get_cache_file_relative_path(RID p_version, int p_group, const String &p_api_name) {
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, String());

	return _get_cache_file_relative_path(version, p_group, p_api_name);
}

String ShaderRD::_version_get_sha1(Version *p_version) const {
	StringBuilder hash_build;

	hash_build.append("[uniforms]");
	hash_build.append(p_version->uniforms.get_data());
	hash_build.append("[vertex_globals]");
	hash_build.append(p_version->vertex_globals.get_data());
	hash_build.append("[fragment_globals]");
	hash_build.append(p_version->fragment_globals.get_data());
	hash_build.append("[compute_globals]");
	hash_build.append(p_version->compute_globals.get_data());
	hash_build.append("[raygen_globals]");
	hash_build.append(p_version->raygen_globals.get_data());
	hash_build.append("[any_hit_globals]");
	hash_build.append(p_version->any_hit_globals.get_data());
	hash_build.append("[closest_hit_globals]");
	hash_build.append(p_version->closest_hit_globals.get_data());
	hash_build.append("[miss_globals]");
	hash_build.append(p_version->miss_globals.get_data());
	hash_build.append("[intersection_globals]");
	hash_build.append(p_version->intersection_globals.get_data());

	Vector<StringName> code_sections;
	for (const KeyValue<StringName, CharString> &E : p_version->code_sections) {
		code_sections.push_back(E.key);
	}
	code_sections.sort_custom<StringName::AlphCompare>();

	for (int i = 0; i < code_sections.size(); i++) {
		hash_build.append(String("[code:") + String(code_sections[i]) + "]");
		hash_build.append(p_version->code_sections[code_sections[i]].get_data());
	}
	for (int i = 0; i < p_version->custom_defines.size(); i++) {
		hash_build.append("[custom_defines:" + itos(i) + "]");
		hash_build.append(p_version->custom_defines[i].get_data());
	}

	return hash_build.as_string().sha1_text();
}

static const char *shader_file_header = "GDSC";
static constexpr uint32_t cache_file_version = 6;
static constexpr uint32_t cache_file_version_v5 = 5;
static constexpr uint32_t SHADER_CACHE_MAX_VARIANT_BYTES = 64u * 1024u * 1024u;
static constexpr uint64_t SHADER_CACHE_MAX_FILE_BYTES = 128ull * 1024ull * 1024ull;
static constexpr uint64_t SHADER_CACHE_SOFT_CAP_BYTES = 128ull * 1024ull * 1024ull;
static constexpr uint64_t SHADER_CACHE_PRUNE_INTERVAL_BYTES = 8ull * 1024ull * 1024ull;
static constexpr uint32_t SHADER_CACHE_PATH_LOCK_STRIPES = 64u;

namespace {

Mutex &get_shader_cache_path_mutex(const String &p_global_path) {
	static Mutex stripes[SHADER_CACHE_PATH_LOCK_STRIPES];
	return stripes[p_global_path.hash() % SHADER_CACHE_PATH_LOCK_STRIPES];
}

String globalize_shader_cache_path(const String &p_path) {
	if (p_path.is_empty()) {
		return p_path;
	}
	if (ProjectSettings::get_singleton() != nullptr) {
		return ProjectSettings::get_singleton()->globalize_path(p_path);
	}
	return p_path;
}

void touch_shader_cache_mtime_throttled(const String &p_global_path) {
#if defined(UNIX_ENABLED) || defined(__APPLE__) || defined(ANDROID_ENABLED)
	if (p_global_path.is_empty() || OS::get_singleton() == nullptr) {
		return;
	}
	const uint64_t mtime = FileAccess::get_modified_time(p_global_path);
	const uint64_t now = static_cast<uint64_t>(OS::get_singleton()->get_unix_time());
	if (mtime == 0 || (now > mtime && (now - mtime) >= 60u)) {
		CharString utf8 = p_global_path.utf8();
		(void)::utimes(utf8.get_data(), nullptr);
	}
#else
	(void)p_global_path;
#endif
}

void remove_dir_recursive_absolute(const String &p_dir_path) {
	Ref<DirAccess> da = DirAccess::open(p_dir_path);
	if (da.is_null()) {
		return;
	}
	da->list_dir_begin();
	String entry = da->get_next();
	while (!entry.is_empty()) {
		if (entry != "." && entry != "..") {
			const String full = p_dir_path.path_join(entry);
			if (da->current_is_dir()) {
				remove_dir_recursive_absolute(full);
			} else {
				DirAccess::remove_absolute(full);
			}
		}
		entry = da->get_next();
	}
	da->list_dir_end();
	DirAccess::remove_absolute(p_dir_path);
}

struct ShaderCacheFileEntry {
	String path;
	uint64_t size = 0;
	uint64_t mtime = 0;
};

void scan_shader_cache_dir_recursive(const String &p_dir_path, bool p_is_root, bool p_startup_cleanup, uint64_t p_now_unix, LocalVector<ShaderCacheFileEntry> &r_entries, uint64_t &r_total_bytes) {
	Ref<DirAccess> da = DirAccess::open(p_dir_path);
	if (da.is_null()) {
		return;
	}
	uint32_t remaining_entries = 0;
	da->list_dir_begin();
	String entry = da->get_next();
	while (!entry.is_empty()) {
		if (entry != "." && entry != "..") {
			const String full = p_dir_path.path_join(entry);
			if (da->current_is_dir()) {
				scan_shader_cache_dir_recursive(full, false, p_startup_cleanup, p_now_unix, r_entries, r_total_bytes);
				if (DirAccess::dir_exists_absolute(full)) {
					++remaining_entries;
				}
			} else if (entry.contains(".tmp.") || entry.ends_with(".tmp")) {
				bool remove_tmp = p_startup_cleanup;
				if (!remove_tmp) {
					const uint64_t mtime = FileAccess::get_modified_time(full);
					if (mtime > 0 && p_now_unix > mtime && (p_now_unix - mtime) >= 60u) {
						remove_tmp = true;
					}
				}
				if (remove_tmp) {
					DirAccess::remove_absolute(full);
				} else {
					++remaining_entries;
				}
			} else {
				const int64_t fsize = FileAccess::get_size(full);
				const uint64_t size_u64 = fsize > 0 ? static_cast<uint64_t>(fsize) : 0u;
				const uint64_t mtime = FileAccess::get_modified_time(full);
				r_entries.push_back(ShaderCacheFileEntry{ full, size_u64, mtime });
				r_total_bytes += size_u64;
				++remaining_entries;
			}
		}
		entry = da->get_next();
	}
	da->list_dir_end();
	if (p_startup_cleanup && !p_is_root && remaining_entries == 0) {
		DirAccess::remove_absolute(p_dir_path);
	}
}

std::atomic<uint64_t> s_shader_cache_bytes_written_since_prune{ 0 };
std::atomic<bool> s_shader_cache_pruning{ false };

struct ScopedAtomicBoolReset {
	std::atomic<bool> &flag;
	explicit ScopedAtomicBoolReset(std::atomic<bool> &p_flag) :
			flag(p_flag) {}
	~ScopedAtomicBoolReset() {
		flag.store(false, std::memory_order_release);
	}
};

struct OptionalMutexLock {
	Mutex *mutex = nullptr;
	explicit OptionalMutexLock(Mutex *p_mutex) :
			mutex(p_mutex) {
		if (mutex != nullptr) {
			mutex->lock();
		}
	}
	~OptionalMutexLock() {
		if (mutex != nullptr) {
			mutex->unlock();
		}
	}
};

} // namespace

bool ShaderRD::load_shader_cache_bytes(const PackedByteArray &p_bytes, const LocalVector<int> &p_group_variants, const Vector<bool> &p_variants_enabled, bool p_allow_v5, Vector<Vector<uint8_t>> &r_variant_data, bool &r_corrupt) {
	r_corrupt = false;
	const size_t total_len = static_cast<size_t>(p_bytes.size());
	if (total_len < 12u || total_len > SHADER_CACHE_MAX_FILE_BYTES) {
		r_corrupt = true;
		return false;
	}
	const uint8_t *ptr = p_bytes.ptr();
	if (memcmp(ptr, shader_file_header, 4) != 0) {
		r_corrupt = true;
		return false;
	}

	uint32_t file_version = 0;
	memcpy(&file_version, ptr + 4, sizeof(uint32_t));

	size_t payload_end = 0;
	if (file_version == cache_file_version) {
		if (total_len < 16u) {
			r_corrupt = true;
			return false;
		}
		payload_end = total_len - sizeof(uint32_t);
		uint32_t stored_crc = 0;
		memcpy(&stored_crc, ptr + payload_end, sizeof(uint32_t));
		const uint32_t computed_crc = static_cast<uint32_t>(crc32(0, ptr, static_cast<uInt>(payload_end)));
		if (computed_crc != stored_crc) {
			r_corrupt = true;
			return false;
		}
	} else if (p_allow_v5 && file_version == cache_file_version_v5) {
		payload_end = total_len;
	} else {
		r_corrupt = true;
		return false;
	}

	uint32_t variant_count = 0;
	memcpy(&variant_count, ptr + 8, sizeof(uint32_t));
	if (variant_count != static_cast<uint32_t>(p_group_variants.size())) {
		r_corrupt = true;
		return false;
	}

	Vector<Vector<uint8_t>> parsed_variants;
	parsed_variants.resize(variant_count);

	size_t pos = 12u;
	for (uint32_t i = 0; i < variant_count; ++i) {
		const int variant_id = p_group_variants[i];
		if (variant_id < 0 || variant_id >= p_variants_enabled.size() || variant_id >= r_variant_data.size()) {
			r_corrupt = true;
			return false;
		}
		if (payload_end - pos < sizeof(uint32_t)) {
			r_corrupt = true;
			return false;
		}
		uint32_t variant_size = 0;
		memcpy(&variant_size, ptr + pos, sizeof(uint32_t));
		pos += sizeof(uint32_t);

		const size_t remaining_bytes = payload_end - pos;
		if (variant_size > remaining_bytes || variant_size > SHADER_CACHE_MAX_VARIANT_BYTES) {
			r_corrupt = true;
			return false;
		}

		if (!p_variants_enabled[variant_id]) {
			pos += variant_size;
			continue;
		}
		if (variant_size == 0) {
			return false;
		}

		Vector<uint8_t> variant_bytes;
		variant_bytes.resize(variant_size);
		memcpy(variant_bytes.ptrw(), ptr + pos, variant_size);
		pos += variant_size;
		parsed_variants.write[i] = std::move(variant_bytes);
	}

	if (pos != payload_end) {
		r_corrupt = true;
		return false;
	}

	for (uint32_t i = 0; i < variant_count; ++i) {
		const int variant_id = p_group_variants[i];
		if (p_variants_enabled[variant_id]) {
			r_variant_data.write[variant_id] = std::move(parsed_variants.write[i]);
		}
	}
	return true;
}

bool ShaderRD::save_shader_cache_file_atomic(const String &p_path, const PackedByteArray &p_bytes) {
	if (p_path.is_empty() || p_bytes.is_empty()) {
		return false;
	}
	const String global_path = globalize_shader_cache_path(p_path);
	MutexLock path_lock(get_shader_cache_path_mutex(global_path));

	const String parent_dir = global_path.get_base_dir();
	if (!parent_dir.is_empty()) {
		DirAccess::make_dir_recursive_absolute(parent_dir);
	}

	const int64_t pid = OS::get_singleton() != nullptr ? int64_t(OS::get_singleton()->get_process_id()) : 0;
	const String tmp_path = vformat("%s.tmp.%d.%x", global_path, pid, int64_t(Thread::get_caller_id()));

	bool write_ok = false;
	{
		Ref<FileAccess> f = FileAccess::open(tmp_path, FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_buffer(p_bytes);
			f->flush();
			write_ok = (f->get_error() == OK);
		}
	}

	if (!write_ok) {
		DirAccess::remove_absolute(tmp_path);
		return false;
	}

	if (DirAccess::rename_absolute(tmp_path, global_path) != OK) {
		DirAccess::remove_absolute(tmp_path);
		return false;
	}
	return true;
}

void ShaderRD::prune_shader_cache_dir(const String &p_dir, uint64_t p_max_bytes, bool p_startup_cleanup) {
	if (p_dir.is_empty()) {
		return;
	}
	if (s_shader_cache_pruning.exchange(true, std::memory_order_acq_rel)) {
		return;
	}
	ScopedAtomicBoolReset prune_guard(s_shader_cache_pruning);

	const String global_dir = globalize_shader_cache_path(p_dir);
	if (!DirAccess::dir_exists_absolute(global_dir)) {
		return;
	}

	const uint64_t now_unix = OS::get_singleton() != nullptr ? static_cast<uint64_t>(OS::get_singleton()->get_unix_time()) : 0u;
	LocalVector<ShaderCacheFileEntry> entries;
	uint64_t total_bytes = 0;
	scan_shader_cache_dir_recursive(global_dir, true, p_startup_cleanup, now_unix, entries, total_bytes);

	if (p_max_bytes == 0 || total_bytes <= p_max_bytes || entries.is_empty()) {
		return;
	}

	std::sort(entries.ptr(), entries.ptr() + entries.size(), [](const ShaderCacheFileEntry &a, const ShaderCacheFileEntry &b) {
		if (a.mtime != b.mtime) {
			return a.mtime < b.mtime;
		}
		return a.path < b.path;
	});

	for (uint32_t i = 0; i < entries.size() && total_bytes > p_max_bytes; ++i) {
		MutexLock path_lock(get_shader_cache_path_mutex(entries[i].path));
		if (DirAccess::remove_absolute(entries[i].path) == OK) {
			total_bytes = (total_bytes >= entries[i].size) ? (total_bytes - entries[i].size) : 0u;
		}
	}
}

String ShaderRD::_get_cache_file_relative_path(Version *p_version, int p_group, const String &p_api_name) {
	String sha1 = _version_get_sha1(p_version);
	return name.path_join(group_sha256[p_group]).path_join(sha1) + "." + p_api_name + ".cache";
}

String ShaderRD::_get_cache_file_path(Version *p_version, int p_group, const String &p_api_name, bool p_user_dir) {
	const String &shader_cache_dir = p_user_dir ? shader_cache_user_dir : shader_cache_res_dir;
	String relative_path = _get_cache_file_relative_path(p_version, p_group, p_api_name);
	return shader_cache_dir.path_join(relative_path);
}

void ShaderRD::_rollback_cache_load(Vector<RID> &r_variants, Vector<Vector<uint8_t>> &r_variant_data, const LocalVector<int> &p_group_indices, const LocalVector<int> &p_loaded_indices, void (*p_free_shader)(RID, void *), void *p_context) {
	for (int index : p_loaded_indices) {
		RID shader = r_variants[index];
		if (shader.is_valid()) {
			r_variants.write[index] = RID();
			p_free_shader(shader, p_context);
		}
	}
	for (int index : p_group_indices) {
		r_variant_data.write[index].clear();
	}
}

void ShaderRD::_load_variant_from_cache_impl(uint32_t p_variant, CompileData p_data, bool p_skip_mobile_gate) {
	uint32_t variant = group_to_variant_map[p_data.group][p_variant];
	QA_PIPELINE_SCOPE(qa_variant, "read/%.68s/%u/%u", name.utf8().get_data(), variant, (unsigned)p_data.group);
	if (!variants_enabled[variant]) {
		if (p_data.version->variants[variant].is_valid()) {
			RD::get_singleton()->free_rid(p_data.version->variants[variant]);
		}
		p_data.version->variants.write[variant] = RID();
		return; // Variant is disabled, return.
	}

	RID shader = RD::get_singleton()->shader_create_from_bytecode_with_samplers(p_data.version->variant_data[variant], p_data.version->variants[variant], immutable_samplers);
	if (shader.is_null()) {
		p_data.version->group_loaded_from_cache.write[p_data.group] = false;
		_compile_variant_impl(p_variant, p_data, p_skip_mobile_gate);
	} else {
		p_data.version->variants.write[variant] = shader;
		if (variant < (uint32_t)p_data.version->variant_compiled.size()) {
			p_data.version->variant_compiled.write[variant] = 1;
		}
	}
}

void ShaderRD::_load_variant_from_cache(uint32_t p_variant, CompileData p_data) {
	_load_variant_from_cache_impl(p_variant, p_data, false);
}

bool ShaderRD::_load_group_cache_bytes(Version *p_version, int p_group) {
	String api_safe_name = String(RD::get_singleton()->get_device_api_name()).validate_filename().to_lower();

	auto try_load_from_dir = [&](bool p_user_dir) -> bool {
		const String raw_path = _get_cache_file_path(p_version, p_group, api_safe_name, p_user_dir);
		const String path = p_user_dir ? globalize_shader_cache_path(raw_path) : raw_path;

		OptionalMutexLock path_lock(p_user_dir ? &get_shader_cache_path_mutex(path) : nullptr);

		Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
		if (f.is_null()) {
			return false;
		}

		const uint64_t file_len = f->get_length();
		bool corrupt = false;
		PackedByteArray file_bytes;
		if (file_len < 12u || file_len > SHADER_CACHE_MAX_FILE_BYTES) {
			corrupt = true;
		} else {
			file_bytes.resize(static_cast<int64_t>(file_len));
			const uint64_t br = f->get_buffer(file_bytes.ptrw(), file_len);
			const Error read_err = f->get_error();
			if (br != file_len || (read_err != OK && read_err != ERR_FILE_EOF)) {
				corrupt = true;
			}
		}
		f.unref();

		bool loaded = false;
		if (!corrupt) {
			loaded = load_shader_cache_bytes(
					file_bytes,
					group_to_variant_map[p_group],
					variants_enabled,
					!p_user_dir,
					p_version->variant_data,
					corrupt);
		}

		if (corrupt && p_user_dir) {
			WARN_PRINT(vformat("Removing corrupt ShaderRD cache file: %s", path));
			DirAccess::remove_absolute(path);
		} else if (loaded && p_user_dir) {
			touch_shader_cache_mtime_throttled(path);
		}
		return loaded;
	};

	bool loaded = false;
	if (shader_cache_user_dir_valid) {
		loaded = try_load_from_dir(true);
	}
	if (!loaded && shader_cache_res_dir_valid) {
		loaded = try_load_from_dir(false);
	}
	if (!loaded) {
		const String &sha1 = _version_get_sha1(p_version);
		print_verbose(vformat("Shader cache miss for %s", name.path_join(group_sha256[p_group]).path_join(sha1)));
		return false;
	}
	return true;
}

bool ShaderRD::_load_from_cache(Version *p_version, int p_group) {
	if (!_load_group_cache_bytes(p_version, p_group)) {
		return false;
	}

	const uint32_t variant_count = group_to_variant_map[p_group].size();
	CompileData compile_data;
	compile_data.version = p_version;
	compile_data.group = p_group;

	// Set before spawning the group task. If a cached shader fails to load, this will be set to `false`, allowing the recompiled shader to be resaved to the cache.
	p_version->group_loaded_from_cache.write[p_group] = true;

	WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &ShaderRD::_load_variant_from_cache, compile_data, variant_count, -1, true, "LoadVariantFromCache");
	p_version->group_compilation_tasks.write[p_group] = group_task;

	return true;
}

void ShaderRD::_save_to_cache(Version *p_version, int p_group) {
	ERR_FAIL_COND(!shader_cache_user_dir_valid);
	String api_safe_name = String(RD::get_singleton()->get_device_api_name()).validate_filename().to_lower();
	const String &path = _get_cache_file_path(p_version, p_group, api_safe_name, true);
	PackedByteArray shader_cache_bytes = ShaderRD::save_shader_cache_bytes(group_to_variant_map[p_group], p_version->variant_data);
	if (save_shader_cache_file_atomic(path, shader_cache_bytes)) {
		const uint64_t written = s_shader_cache_bytes_written_since_prune.fetch_add(static_cast<uint64_t>(shader_cache_bytes.size()), std::memory_order_relaxed) + static_cast<uint64_t>(shader_cache_bytes.size());
		if (written >= SHADER_CACHE_PRUNE_INTERVAL_BYTES) {
			s_shader_cache_bytes_written_since_prune.store(0u, std::memory_order_relaxed);
			prune_shader_cache_dir(shader_cache_user_dir, SHADER_CACHE_SOFT_CAP_BYTES, false);
		}
	}
}

void ShaderRD::_allocate_placeholders(Version *p_version, int p_group) {
	ERR_FAIL_COND(p_version->variants.is_empty());

	for (uint32_t i = 0; i < group_to_variant_map[p_group].size(); i++) {
		int variant_id = group_to_variant_map[p_group][i];
		if (!variants_enabled[variant_id]) {
			p_version->variants.write[variant_id] = RID();
			continue;
		}
		RID shader = RD::get_singleton()->shader_create_placeholder();
		{
			p_version->variants.write[variant_id] = shader;
		}
	}
}

// Try to compile all variants for a given group.
// Will skip variants that are disabled.
void ShaderRD::_compile_version_start(Version *p_version, int p_group) {
	if (!_version_group_enabled(p_version, p_group)) {
		return;
	}

	p_version->dirty = false;

#if ENABLE_SHADER_CACHE
	if (shader_cache_user_dir_valid || shader_cache_res_dir_valid) {
		if (_load_from_cache(p_version, p_group)) {
			return;
		}
	}
#endif

	CompileData compile_data;
	compile_data.version = p_version;
	compile_data.group = p_group;

	const int variant_count = group_to_variant_map[p_group].size();
#if defined(MACOS_ENABLED) || defined(IOS_ENABLED) || defined(ANDROID_ENABLED)
	// BUG-231 / W40-A1: Cap concurrent cold shader-variant compilation tasks on unified-memory
	// macOS / iOS / Android hosts so glslang + SPIRV-Cross do not fan out across all cores
	// and accumulate N parallel allocator magazines during startup.
	const int compile_tasks = variant_count > 1 ? MIN(2, variant_count) : -1;
#else
	const int compile_tasks = -1;
#endif
	WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &ShaderRD::_compile_variant, compile_data, variant_count, compile_tasks, true, SNAME("ShaderCompilation"));
	p_version->group_compilation_tasks.write[p_group] = group_task;
	p_version->group_loaded_from_cache.write[p_group] = false;
}

void ShaderRD::_cleanup_failed_optional_group(Version *p_version, int p_group) {
	// Optional/lazy group failure: clean up ONLY this group's variants and leave
	// sibling compiled groups and p_version->valid completely intact.
	RD *rd = RD::get_singleton();
	for (uint32_t i = 0; i < group_to_variant_map[p_group].size(); i++) {
		int variant_id = group_to_variant_map[p_group][i];
		if (variant_id < p_version->variants.size() && p_version->variants[variant_id].is_valid()) {
			if (!(rd && rd->native_immutable_resource_is_held(p_version->variants[variant_id]))) {
				if (rd) {
					rd->free_rid(p_version->variants[variant_id]);
				}
				p_version->variants.write[variant_id] = RID();
			}
		}
		if (variant_id < p_version->variant_data.size()) {
			p_version->variant_data.write[variant_id].clear();
		}
		if (variant_id < p_version->variant_compiled.size()) {
			p_version->variant_compiled.write[variant_id] = 0;
		}
	}
	if (p_group < p_version->groups_enabled.size()) {
		p_version->groups_enabled.write[p_group] = false;
	}
}

bool ShaderRD::_compile_version_end_impl(Version *p_version, int p_group, bool p_optional) {
	if (p_version->group_compilation_tasks.size() <= p_group || p_version->group_compilation_tasks[p_group] == 0) {
		return p_version->valid;
	}
	WorkerThreadPool::GroupID group_task = p_version->group_compilation_tasks[p_group];
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group_task);
	p_version->group_compilation_tasks.write[p_group] = 0;

	bool all_valid = true;

	for (uint32_t i = 0; i < group_to_variant_map[p_group].size(); i++) {
		int variant_id = group_to_variant_map[p_group][i];
		if (!variants_enabled[variant_id]) {
			continue; // Disabled.
		}
		if (p_version->variants[variant_id].is_null()) {
			all_valid = false;
			break;
		}
	}

	if (!all_valid) {
		if (p_optional) {
			_cleanup_failed_optional_group(p_version, p_group);
			return false;
		}
		// Wait for any sibling groups still executing on WorkerThreadPool before
		// freeing and clearing shared variant arrays (prevents concurrent OOB/UAF).
		for (int other = 0; other < p_version->group_compilation_tasks.size(); other++) {
			WorkerThreadPool::GroupID other_task = p_version->group_compilation_tasks[other];
			if (other_task != 0) {
				WorkerThreadPool::get_singleton()->wait_for_group_task_completion(other_task);
				p_version->group_compilation_tasks.write[other] = 0;
			}
		}

		// Protect natively held variant RIDs (e.g. an already-ready group held via
		// NativeImmutableHold while an unrelated sibling group failed).
		RD *rd = RD::get_singleton();
		bool any_held = false;
		if (rd) {
			for (int i = 0; i < p_version->variants.size(); i++) {
				if (p_version->variants[i].is_valid() && rd->native_immutable_resource_is_held(p_version->variants[i])) {
					any_held = true;
					break;
				}
			}
		}

		// Clear unheld versions; never free a held shader RID or clear the variants
		// vector out from under it (version_native_is_held() scans p_version->variants).
		for (int i = 0; i < p_version->variants.size(); i++) {
			if (p_version->variants[i].is_valid()) {
				if (any_held && rd && rd->native_immutable_resource_is_held(p_version->variants[i])) {
					continue;
				}
				if (rd) {
					rd->free_rid(p_version->variants[i]);
				}
				p_version->variants.write[i] = RID();
				if (i < p_version->variant_data.size()) {
					p_version->variant_data.write[i].clear();
				}
				if (i < p_version->variant_compiled.size()) {
					p_version->variant_compiled.write[i] = 0;
				}
			}
		}

		if (!any_held) {
			p_version->variants.clear();
			p_version->variant_data.clear();
			p_version->variant_compiled.clear();
		}
		p_version->valid = false;
		return false;
	}
#if ENABLE_SHADER_CACHE
	else if (shader_cache_user_dir_valid && !p_version->group_loaded_from_cache[p_group]) {
		_save_to_cache(p_version, p_group);
	}
#endif

	for (uint32_t i = 0; i < group_to_variant_map[p_group].size(); i++) {
		int variant_id = group_to_variant_map[p_group][i];
		if (variant_id < p_version->variant_data.size()) {
			p_version->variant_data.write[variant_id].clear();
		}
	}

	p_version->valid = true;
	return true;
}

void ShaderRD::_compile_version_end(Version *p_version, int p_group) {
	(void)_compile_version_end_impl(p_version, p_group, false);
}

void ShaderRD::_compile_ensure_finished(Version *p_version) {
	// Wait for compilation of existing groups if necessary.
	for (int i = 0; i < group_enabled.size(); i++) {
		_compile_version_end(p_version, i);
	}
}

void ShaderRD::_version_set(Version *p_version, const HashMap<String, String> &p_code, const Vector<String> &p_custom_defines) {
	p_version->code_sections.clear();
	for (const KeyValue<String, String> &E : p_code) {
		p_version->code_sections[StringName(E.key.to_upper())] = E.value.utf8();
	}

	p_version->custom_defines.clear();
	for (const String &custom_define : p_custom_defines) {
		p_version->custom_defines.push_back(custom_define.utf8());
	}

	p_version->dirty = true;
	if (p_version->initialize_needed) {
		_initialize_version(p_version);
		for (int i = 0; i < group_enabled.size(); i++) {
			if (!_version_group_enabled(p_version, i)) {
				_allocate_placeholders(p_version, i);
				continue;
			}
			_compile_version_start(p_version, i);
		}
		p_version->initialize_needed = false;
	}
}

void ShaderRD::version_set_code(RID p_version, const HashMap<String, String> &p_code, const String &p_uniforms, const String &p_vertex_globals, const String &p_fragment_globals, const Vector<String> &p_custom_defines) {
	ERR_FAIL_COND(pipeline_type != RD::PIPELINE_TYPE_RASTERIZATION);

	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL(version);
	ERR_FAIL_COND_MSG(version_native_is_held(p_version), "Shader native inputs are immutable while retained.");

	MutexLock lock(*version->mutex);

	_compile_ensure_finished(version);

	version->vertex_globals = p_vertex_globals.utf8();
	version->fragment_globals = p_fragment_globals.utf8();
	version->uniforms = p_uniforms.utf8();

	_version_set(version, p_code, p_custom_defines);
}

void ShaderRD::version_set_compute_code(RID p_version, const HashMap<String, String> &p_code, const String &p_uniforms, const String &p_compute_globals, const Vector<String> &p_custom_defines) {
	ERR_FAIL_COND(pipeline_type != RD::PIPELINE_TYPE_COMPUTE);

	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL(version);
	ERR_FAIL_COND_MSG(version_native_is_held(p_version), "Shader native inputs are immutable while retained.");

	MutexLock lock(*version->mutex);

	_compile_ensure_finished(version);

	version->compute_globals = p_compute_globals.utf8();
	version->uniforms = p_uniforms.utf8();

	_version_set(version, p_code, p_custom_defines);
}

void ShaderRD::version_set_raytracing_code(RID p_version, const HashMap<String, String> &p_code, const String &p_uniforms, const String &p_raygen_globals, const String &p_any_hit_globals, const String &p_closest_hit_globals, const String &p_miss_globals, const String &p_intersection_globals, const Vector<String> &p_custom_defines) {
	ERR_FAIL_COND(pipeline_type != RD::PIPELINE_TYPE_RAYTRACING);

	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL(version);
	ERR_FAIL_COND_MSG(version_native_is_held(p_version), "Shader native inputs are immutable while retained.");

	version->raygen_globals = p_raygen_globals.utf8();
	version->any_hit_globals = p_any_hit_globals.utf8();
	version->closest_hit_globals = p_closest_hit_globals.utf8();
	version->miss_globals = p_miss_globals.utf8();
	version->intersection_globals = p_intersection_globals.utf8();
	version->uniforms = p_uniforms.utf8();

	_version_set(version, p_code, p_custom_defines);
}

Error ShaderRD::version_get_native_shader_if_ready(RID p_version, int p_variant, RID &r_shader, uint64_t &r_input_mask) {
	auto *rd = RD::get_singleton();
	if (!rd || !rd->native_immutable_is_render_thread()) {
		return ERR_UNAUTHORIZED;
	}
	if (p_variant < 0 || p_variant >= variant_defines.size()) {
		return ERR_INVALID_PARAMETER;
	}
	if (!variants_enabled[p_variant]) {
		return ERR_UNAVAILABLE;
	}
	Version *version = version_owner.get_or_null(p_version);
	if (!version) {
		return ERR_INVALID_PARAMETER;
	}
	MutexLock lock(*version->mutex);
	const int requested_group = variant_to_group[p_variant];
	if (!_version_group_enabled(version, requested_group)) {
		return ERR_UNAVAILABLE;
	}
	if (version->dirty || version->initialize_needed) {
		return ERR_BUSY;
	}
	// Only block on the requested variant's own group so unrelated groups
	// (e.g. GBUFFER_PASS / SHADOW_PASS queued behind MobileShaderCompileGate)
	// cannot stall external particle COLOR_PASS readiness.
	if (requested_group >= 0 && requested_group < version->group_compilation_tasks.size() &&
			version->group_compilation_tasks[requested_group] != 0) {
		return ERR_BUSY;
	}
	if (!version->valid) {
		return ERR_UNAVAILABLE;
	}
	if (p_variant >= version->variants.size()) {
		return ERR_UNAVAILABLE;
	}
	const RID shader = version->variants[p_variant];
	const bool has_compiled_variant = (p_variant < version->variant_compiled.size() && version->variant_compiled[p_variant] != 0) ||
			(p_variant < version->variant_data.size() && !version->variant_data[p_variant].is_empty());
	// Disabled groups own placeholders; failed compilation can leave one behind.
	if (shader.is_null() || !has_compiled_variant) {
		return ERR_UNAVAILABLE;
	}
	uint64_t input_mask = 0;
	const Error ready = rd->shader_get_native_vertex_input_mask_if_ready(shader, input_mask);
	if (ready != OK) {
		return ready;
	}
	r_shader = shader;
	r_input_mask = input_mask;
	return OK;
}

bool ShaderRD::version_native_shader_is_ready(RID p_version, RID p_shader) {
	Version *version = version_owner.get_or_null(p_version);
	if (!version || p_shader.is_null()) {
		return false;
	}
	MutexLock lock(*version->mutex);
	if (version->dirty || version->initialize_needed || !version->valid) {
		return false;
	}
	const int64_t variant_idx = version->variants.find(p_shader);
	if (variant_idx < 0 || variant_idx >= variant_to_group.size() || !variants_enabled[variant_idx]) {
		return false;
	}
	const int group = int(variant_to_group[variant_idx]);
	if (group < 0 || !_version_group_enabled(version, group)) {
		return false;
	}
	if (group < version->group_compilation_tasks.size() && version->group_compilation_tasks[group] != 0) {
		return false;
	}
	const bool has_compiled_variant = (variant_idx < version->variant_compiled.size() && version->variant_compiled[variant_idx] != 0) ||
			(variant_idx < version->variant_data.size() && !version->variant_data[variant_idx].is_empty());
	return has_compiled_variant;
}

bool ShaderRD::version_native_is_held(RID p_version) {
	Version *version = version_owner.get_or_null(p_version);
	if (!version || !RD::get_singleton()) {
		return false;
	}
	MutexLock lock(*version->mutex);
	for (RID shader : version->variants) {
		if (RD::get_singleton()->native_immutable_resource_is_held(shader)) {
			return true;
		}
	}
	return false;
}

bool ShaderRD::version_is_valid(RID p_version) {
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, false);

	MutexLock lock(*version->mutex);

	if (version->dirty) {
		_initialize_version(version);
		for (int i = 0; i < group_enabled.size(); i++) {
			if (!_version_group_enabled(version, i)) {
				_allocate_placeholders(version, i);
				continue;
			}
			_compile_version_start(version, i);
		}
	}

	_compile_ensure_finished(version);

	return version->valid;
}

bool ShaderRD::version_free(RID p_version) {
	if (version_owner.owns(p_version)) {
		{
			MutexLock lock(versions_mutex);
			version_mutexes.erase(p_version);
		}

		Version *version = version_owner.get_or_null(p_version);
		if (version->embedded) {
			MutexLock lock(shader_versions_embedded_set_mutex);
			shader_versions_embedded_set.erase({ this, p_version });
		}

		// free() destroys Version and makes its slot reusable. Keep the original
		// mutex independently so cleanup never reads the released slot.
		Mutex *const version_mutex = version->mutex;
		version_mutex->lock();
		_clear_version(version);
		version_owner.free(p_version);
		version_mutex->unlock();
		memdelete(version_mutex);
	} else {
		return false;
	}

	return true;
}

void ShaderRD::set_variant_enabled(int p_variant, bool p_enabled) {
	ERR_FAIL_COND(version_owner.get_rid_count() > 0); //versions exist
	ERR_FAIL_INDEX(p_variant, variants_enabled.size());
	variants_enabled.write[p_variant] = p_enabled;
}

bool ShaderRD::is_variant_enabled(int p_variant) const {
	ERR_FAIL_INDEX_V(p_variant, variants_enabled.size(), false);
	return variants_enabled[p_variant];
}

int64_t ShaderRD::get_variant_count() const {
	return variants_enabled.size();
}

int ShaderRD::get_variant_to_group(int p_variant) const {
	return variant_to_group[p_variant];
}

void ShaderRD::enable_group(int p_group) {
	ERR_FAIL_INDEX(p_group, group_enabled.size());

	if (group_enabled[p_group]) {
		// Group already enabled, do nothing.
		return;
	}

	group_enabled.write[p_group] = true;

	// Compile all versions again to include the new group.
	for (const RID &version_rid : version_owner.get_owned_list()) {
		Version *version = version_owner.get_or_null(version_rid);
		version->mutex->lock();
		const bool already_enabled = p_group < version->groups_enabled.size() && version->groups_enabled[p_group];
		// A pending code change must refresh every enabled group together on
		// the next version access. Compiling only this group would clear dirty
		// and leave the existing groups on their previous source.
		if (!version->dirty && !already_enabled) {
			_compile_version_start(version, p_group);
		}
		version->mutex->unlock();
	}
}

void ShaderRD::version_enable_group(RID p_version, int p_group) {
	ERR_FAIL_INDEX(p_group, group_enabled.size());
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL(version);

	MutexLock lock(*version->mutex);
	if (version->groups_enabled.size() < group_enabled.size()) {
		version->groups_enabled.resize_initialized(group_enabled.size());
	}
	if (group_enabled[p_group] || version->groups_enabled[p_group]) {
		return;
	}
	version->groups_enabled.write[p_group] = true;
	if (!version->dirty) {
		_compile_version_start(version, p_group);
	}
}

bool ShaderRD::version_start_group_compile(RID p_version, int p_group) {
	ERR_FAIL_INDEX_V(p_group, group_enabled.size(), false);
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, false);

	MutexLock lock(*version->mutex);
	if (version->groups_enabled.size() < group_enabled.size()) {
		version->groups_enabled.resize_initialized(group_enabled.size());
	}
	if (version->dirty) {
		version->groups_enabled.write[p_group] = true;
		_initialize_version(version);
		for (int i = 0; i < group_enabled.size(); i++) {
			if (!_version_group_enabled(version, i)) {
				_allocate_placeholders(version, i);
				continue;
			}
			_compile_version_start(version, i);
		}
		version->initialize_needed = false;
		return true;
	}
	// A sibling compile failure may have retired the entire variant array.
	// Only a new shader revision can initialize it again.
	if (version->variants.is_empty() || _version_group_enabled(version, p_group)) {
		return false;
	}
	version->groups_enabled.write[p_group] = true;
	_compile_version_start(version, p_group);
	return true;
}

bool ShaderRD::version_is_group_compile_done(RID p_version, int p_group) {
	ERR_FAIL_INDEX_V(p_group, group_enabled.size(), true);
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, true);

	MutexLock lock(*version->mutex);
	if (version->dirty || !_version_group_enabled(version, p_group)) {
		return false;
	}
	if (p_group >= version->group_compilation_tasks.size()) {
		return true;
	}
	WorkerThreadPool::GroupID group_task = version->group_compilation_tasks[p_group];
	if (group_task == 0) {
		return true;
	}
	return WorkerThreadPool::get_singleton()->is_group_task_completed(group_task);
}

bool ShaderRD::version_finish_group_compile(RID p_version, int p_group) {
	return version_finish_group_compile_optional(p_version, p_group, false);
}

bool ShaderRD::version_finish_group_compile_optional(RID p_version, int p_group, bool p_optional) {
	ERR_FAIL_INDEX_V(p_group, group_enabled.size(), false);
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, false);

	MutexLock lock(*version->mutex);
	if (version->dirty || !_version_group_enabled(version, p_group)) {
		return false;
	}
	return _compile_version_end_impl(version, p_group, p_optional);
}

bool ShaderRD::version_compile_group_sync_optional(RID p_version, int p_group) {
	ERR_FAIL_INDEX_V(p_group, group_enabled.size(), false);
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, false);

	MutexLock lock(*version->mutex);
	if (version->groups_enabled.size() < group_enabled.size()) {
		version->groups_enabled.resize_initialized(group_enabled.size());
	}
	if (version->dirty || version->variants.is_empty()) {
		return false;
	}
	if (p_group < version->group_compilation_tasks.size() && version->group_compilation_tasks[p_group] != 0) {
		// Optional lazy groups must never block waiting on WorkerThreadPool here
		// (caller may hold RD::_thread_safe_ recursively).
		return false;
	}
	if (_version_group_enabled(version, p_group)) {
		for (uint32_t i = 0; i < group_to_variant_map[p_group].size(); i++) {
			const int variant_id = group_to_variant_map[p_group][i];
			if (!variants_enabled[variant_id]) {
				continue;
			}
			if (variant_id >= version->variants.size() || version->variants[variant_id].is_null() ||
					variant_id >= version->variant_compiled.size() || version->variant_compiled[variant_id] == 0) {
				return false;
			}
		}
		return true;
	}

	version->groups_enabled.write[p_group] = true;
	if (p_group >= version->group_loaded_from_cache.size()) {
		version->group_loaded_from_cache.resize_initialized(group_enabled.size());
	}

	CompileData compile_data;
	compile_data.version = version;
	compile_data.group = p_group;

	const uint32_t variant_count = group_to_variant_map[p_group].size();
	bool loaded_from_cache = false;
#if ENABLE_SHADER_CACHE
	if (shader_cache_user_dir_valid || shader_cache_res_dir_valid) {
		loaded_from_cache = _load_group_cache_bytes(version, p_group);
	}
#endif
	version->group_loaded_from_cache.write[p_group] = loaded_from_cache;

	// Run directly on the calling thread with MobileShaderCompileGate skipped:
	// avoids both WorkerThreadPool -> RD::_thread_safe_ self-deadlock and
	// MobileShaderCompileGate <-> RD::_thread_safe_ ABBA lock inversion.
	if (loaded_from_cache) {
		for (uint32_t i = 0; i < variant_count; i++) {
			_load_variant_from_cache_impl(i, compile_data, /*p_skip_mobile_gate=*/true);
		}
	} else {
		for (uint32_t i = 0; i < variant_count; i++) {
			_compile_variant_impl(i, compile_data, /*p_skip_mobile_gate=*/true);
		}
	}

	bool all_valid = true;
	for (uint32_t i = 0; i < variant_count; i++) {
		const int variant_id = group_to_variant_map[p_group][i];
		if (!variants_enabled[variant_id]) {
			continue;
		}
		if (variant_id >= version->variants.size() || version->variants[variant_id].is_null() ||
				variant_id >= version->variant_compiled.size() || version->variant_compiled[variant_id] == 0) {
			all_valid = false;
			break;
		}
	}

	if (!all_valid) {
		_cleanup_failed_optional_group(version, p_group);
		return false;
	}

#if ENABLE_SHADER_CACHE
	if (shader_cache_user_dir_valid && !version->group_loaded_from_cache[p_group]) {
		_save_to_cache(version, p_group);
	}
#endif

	for (uint32_t i = 0; i < variant_count; i++) {
		const int variant_id = group_to_variant_map[p_group][i];
		if (variant_id < version->variant_data.size()) {
			version->variant_data.write[variant_id].clear();
		}
	}

	version->valid = true;
	return true;
}

void ShaderRD::version_poll_finish_completed_groups(RID p_version) {
	Version *version = version_owner.get_or_null(p_version);
	if (!version) {
		return;
	}
	MutexLock lock(*version->mutex);
	if (version->dirty) {
		return;
	}
	for (int g = 0; g < version->group_compilation_tasks.size(); g++) {
		WorkerThreadPool::GroupID group_task = version->group_compilation_tasks[g];
		if (group_task != 0 && WorkerThreadPool::get_singleton()->is_group_task_completed(group_task)) {
			// A failed group retires the whole version in _compile_version_end().
			// Defer that cleanup while sibling workers still own the arrays:
			// polling must never turn into a wait on an unfinished sibling.
			for (int variant : group_to_variant_map[g]) {
				if (variants_enabled[variant] && version->variants[variant].is_null()) {
					for (WorkerThreadPool::GroupID sibling : version->group_compilation_tasks) {
						if (sibling && !WorkerThreadPool::get_singleton()->is_group_task_completed(sibling)) {
							return;
						}
					}
					break;
				}
			}
			_compile_version_end(version, g);
			if (version->variants.is_empty()) {
				break;
			}
		}
	}
}

bool ShaderRD::version_is_group_enabled(RID p_version, int p_group) {
	ERR_FAIL_INDEX_V(p_group, group_enabled.size(), false);
	Version *version = version_owner.get_or_null(p_version);
	ERR_FAIL_NULL_V(version, false);
	MutexLock lock(*version->mutex);
	return _version_group_enabled(version, p_group);
}

bool ShaderRD::is_group_enabled(int p_group) const {
	return group_enabled[p_group];
}

int64_t ShaderRD::get_group_count() const {
	return group_enabled.size();
}

const LocalVector<int> &ShaderRD::get_group_to_variants(int p_group) const {
	return group_to_variant_map[p_group];
}

const String &ShaderRD::get_name() const {
	return name;
}

const Vector<uint64_t> &ShaderRD::get_dynamic_buffers() const {
	return dynamic_buffers;
}

bool ShaderRD::shader_cache_cleanup_on_start = false;

ShaderRD::ShaderRD() {
	// Do not feel forced to use this, in most cases it makes little to no difference.
	bool use_32_threads = false;
	if (RD::get_singleton() && RD::get_singleton()->get_device_vendor_name() == "NVIDIA") {
		use_32_threads = true;
	}
	String base_compute_define_text;
	if (use_32_threads) {
		base_compute_define_text = "\n#define NATIVE_LOCAL_GROUP_SIZE 32\n#define NATIVE_LOCAL_SIZE_2D_X 8\n#define NATIVE_LOCAL_SIZE_2D_Y 4\n";
	} else {
		base_compute_define_text = "\n#define NATIVE_LOCAL_GROUP_SIZE 64\n#define NATIVE_LOCAL_SIZE_2D_X 8\n#define NATIVE_LOCAL_SIZE_2D_Y 8\n";
	}

	base_compute_defines = base_compute_define_text.ascii();
}

void ShaderRD::initialize(const Vector<String> &p_variant_defines, const String &p_general_defines, const Vector<RD::PipelineImmutableSampler> &p_immutable_samplers, const Vector<uint64_t> &p_dynamic_buffers) {
	ERR_FAIL_COND(variant_defines.size());
	ERR_FAIL_COND(p_variant_defines.is_empty());

	general_defines = p_general_defines.utf8();
	immutable_samplers = p_immutable_samplers;
	dynamic_buffers = p_dynamic_buffers;

	// When initialized this way, there is just one group and its always enabled.
	group_to_variant_map.insert(0, LocalVector<int>{});
	group_enabled.push_back(true);

	for (int i = 0; i < p_variant_defines.size(); i++) {
		variant_defines.push_back(VariantDefine(0, p_variant_defines[i], true));
		variants_enabled.push_back(true);
		variant_to_group.push_back(0);
		group_to_variant_map[0].push_back(i);
	}

	if (!shader_cache_user_dir.is_empty() || !shader_cache_res_dir.is_empty()) {
		group_sha256.resize(1);
		_initialize_cache();
	}
}

void ShaderRD::_initialize_cache() {
	shader_cache_user_dir_valid = !shader_cache_user_dir.is_empty();
	shader_cache_res_dir_valid = !shader_cache_res_dir.is_empty();
	if (!shader_cache_user_dir_valid && !shader_cache_res_dir_valid) {
		return;
	}

	HashSet<String> active_group_hashes;
	for (const KeyValue<int, LocalVector<int>> &E : group_to_variant_map) {
		StringBuilder hash_build;

		hash_build.append("[base_hash]");
		hash_build.append(base_sha256);
		hash_build.append("[general_defines]");
		hash_build.append(general_defines.get_data());
		hash_build.append("[group_id]");
		hash_build.append(itos(E.key));
		for (uint32_t i = 0; i < E.value.size(); i++) {
			hash_build.append("[variant_defines:" + itos(E.value[i]) + "]");
			hash_build.append(variant_defines[E.value[i]].text.get_data());
			if (!variant_defines[E.value[i]].use_dynamic_buffers) {
				hash_build.append("[static_buffers]");
			}
		}

		for (const uint64_t dyn_buffer : dynamic_buffers) {
			hash_build.append("[dynamic_buffer]");
			hash_build.append(uitos(dyn_buffer));
		}

		group_sha256[E.key] = hash_build.as_string().sha256_text();
		active_group_hashes.insert(group_sha256[E.key]);

		if (shader_cache_user_dir_valid) {
			// Validate if it's possible to write to all the directories required in the user directory.
			Ref<DirAccess> d = DirAccess::open(shader_cache_user_dir);
			if (d.is_null()) {
				shader_cache_user_dir_valid = false;
				ERR_PRINT(vformat("Unable to open shader cache directory at %s.", shader_cache_user_dir));
			} else {
				if (d->change_dir(name) != OK) {
					Error err = d->make_dir(name);
					if (err != OK) {
						shader_cache_user_dir_valid = false;
						ERR_PRINT(vformat("Unable to create shader cache directory %s at %s.", name, shader_cache_user_dir));
					} else {
						d->change_dir(name);
					}
				}
				if (shader_cache_user_dir_valid && d->change_dir(group_sha256[E.key]) != OK) {
					Error err = d->make_dir(group_sha256[E.key]);
					if (err != OK) {
						shader_cache_user_dir_valid = false;
						ERR_PRINT(vformat("Unable to create shader cache directory %s/%s at %s.", name, group_sha256[E.key], shader_cache_user_dir));
					}
				}
			}
		}

		print_verbose("Shader '" + name + "' (group " + itos(E.key) + ") SHA256: " + group_sha256[E.key]);
	}

	if (shader_cache_user_dir_valid && !name.is_empty()) {
		// Prune stale group_sha256 orphan directories from previous builds under <user_dir>/<name>/.
		const String shader_dir = globalize_shader_cache_path(shader_cache_user_dir).path_join(name);
		Ref<DirAccess> sd = DirAccess::open(shader_dir);
		if (sd.is_valid()) {
			sd->list_dir_begin();
			String entry = sd->get_next();
			while (!entry.is_empty()) {
				if (entry != "." && entry != "..") {
					const String full = shader_dir.path_join(entry);
					if (sd->current_is_dir() && !active_group_hashes.has(entry)) {
						remove_dir_recursive_absolute(full);
					} else if (!sd->current_is_dir() && (entry.contains(".tmp.") || entry.ends_with(".tmp"))) {
						DirAccess::remove_absolute(full);
					}
				}
				entry = sd->get_next();
			}
			sd->list_dir_end();
		}
	}
}

// Same as above, but allows specifying shader compilation groups.
void ShaderRD::initialize(const Vector<VariantDefine> &p_variant_defines, const String &p_general_defines, const Vector<RD::PipelineImmutableSampler> &p_immutable_samplers, const Vector<uint64_t> &p_dynamic_buffers) {
	ERR_FAIL_COND(variant_defines.size());
	ERR_FAIL_COND(p_variant_defines.is_empty());

	general_defines = p_general_defines.utf8();
	immutable_samplers = p_immutable_samplers;
	dynamic_buffers = p_dynamic_buffers;

	int max_group_id = 0;

	for (int i = 0; i < p_variant_defines.size(); i++) {
		// Fill variant array.
		variant_defines.push_back(p_variant_defines[i]);
		variants_enabled.push_back(true);
		variant_to_group.push_back(p_variant_defines[i].group);

		// Map variant array index to group id, so we can iterate over groups later.
		if (!group_to_variant_map.has(p_variant_defines[i].group)) {
			group_to_variant_map.insert(p_variant_defines[i].group, LocalVector<int>{});
		}
		group_to_variant_map[p_variant_defines[i].group].push_back(i);

		// Track max size.
		if (p_variant_defines[i].group > max_group_id) {
			max_group_id = p_variant_defines[i].group;
		}
	}

	// Set all to groups to false, then enable those that should be default.
	group_enabled.resize_initialized(max_group_id + 1);
	bool *enabled_ptr = group_enabled.ptrw();
	for (int i = 0; i < p_variant_defines.size(); i++) {
		if (p_variant_defines[i].default_enabled) {
			enabled_ptr[p_variant_defines[i].group] = true;
		}
	}

	if (!shader_cache_user_dir.is_empty() || !shader_cache_res_dir.is_empty()) {
		group_sha256.resize(max_group_id + 1);
		_initialize_cache();
	}
}

void ShaderRD::shaders_embedded_set_lock() {
	shader_versions_embedded_set_mutex.lock();
}

const ShaderRD::ShaderVersionPairSet &ShaderRD::shaders_embedded_set_get() {
	return shader_versions_embedded_set;
}

void ShaderRD::shaders_embedded_set_unlock() {
	shader_versions_embedded_set_mutex.unlock();
}

void ShaderRD::set_shader_cache_user_dir(const String &p_dir) {
	shader_cache_user_dir = p_dir;
}

const String &ShaderRD::get_shader_cache_user_dir() {
	return shader_cache_user_dir;
}

void ShaderRD::set_shader_cache_res_dir(const String &p_dir) {
	shader_cache_res_dir = p_dir;
}

const String &ShaderRD::get_shader_cache_res_dir() {
	return shader_cache_res_dir;
}

void ShaderRD::set_shader_cache_save_compressed(bool p_enable) {
	shader_cache_save_compressed = p_enable;
}

void ShaderRD::set_shader_cache_save_compressed_zstd(bool p_enable) {
	shader_cache_save_compressed_zstd = p_enable;
}

void ShaderRD::set_shader_cache_save_debug(bool p_enable) {
	shader_cache_save_debug = p_enable;
}

Vector<RD::ShaderStageSPIRVData> ShaderRD::compile_stages(const Vector<String> &p_stage_sources, const Vector<uint64_t> &p_dynamic_buffers) {
	RD::ShaderStageSPIRVData stage;
	Vector<RD::ShaderStageSPIRVData> stages;
	String error;
	RD::ShaderStage compilation_failed_stage = RD::SHADER_STAGE_MAX;
	bool compilation_failed = false;
	for (int64_t i = 0; i < p_stage_sources.size() && !compilation_failed; i++) {
		if (p_stage_sources[i].is_empty()) {
			continue;
		}

		stage.spirv = RD::get_singleton()->shader_compile_spirv_from_source(RD::ShaderStage(i), p_stage_sources[i], RD::SHADER_LANGUAGE_GLSL, &error);
		stage.dynamic_buffers = p_dynamic_buffers;
		stage.shader_stage = RD::ShaderStage(i);
		if (!stage.spirv.is_empty()) {
			stages.push_back(stage);

		} else {
			compilation_failed_stage = RD::ShaderStage(i);
			compilation_failed = true;
		}
	}

	if (compilation_failed) {
		ERR_PRINT("Error compiling " + String(compilation_failed_stage == RD::SHADER_STAGE_COMPUTE ? "Compute " : (compilation_failed_stage == RD::SHADER_STAGE_VERTEX ? "Vertex" : "Fragment")) + " shader.");
		ERR_PRINT(error);

#ifdef DEBUG_ENABLED
		ERR_PRINT("code:\n" + p_stage_sources[compilation_failed_stage].get_with_code_lines());
#endif

		return Vector<RD::ShaderStageSPIRVData>();
	} else {
		return stages;
	}
}

PackedByteArray ShaderRD::save_shader_cache_bytes(const LocalVector<int> &p_variants, const Vector<Vector<uint8_t>> &p_variant_data) {
	uint32_t variant_count = p_variants.size();
	PackedByteArray bytes;
	int64_t total_size = 4 + sizeof(uint32_t) * 2;
	for (uint32_t i = 0; i < variant_count; i++) {
		total_size += sizeof(uint32_t) + p_variant_data[p_variants[i]].size();
	}
	// Trailing CRC32 checksum (v6).
	total_size += sizeof(uint32_t);

	bytes.resize(total_size);

	uint8_t *bytes_ptr = bytes.ptrw();
	memcpy(bytes_ptr, shader_file_header, 4);
	bytes_ptr += 4;

	const uint32_t version = cache_file_version;
	memcpy(bytes_ptr, &version, sizeof(uint32_t));
	bytes_ptr += sizeof(uint32_t);

	memcpy(bytes_ptr, &variant_count, sizeof(uint32_t));
	bytes_ptr += sizeof(uint32_t);

	for (uint32_t i = 0; i < variant_count; i++) {
		int variant_id = p_variants[i];
		const uint32_t vsize = static_cast<uint32_t>(p_variant_data[variant_id].size());
		memcpy(bytes_ptr, &vsize, sizeof(uint32_t));
		bytes_ptr += sizeof(uint32_t);

		if (vsize > 0) {
			memcpy(bytes_ptr, p_variant_data[variant_id].ptr(), vsize);
			bytes_ptr += vsize;
		}
	}

	const size_t payload_bytes = static_cast<size_t>(bytes_ptr - bytes.ptrw());
	const uint32_t checksum = static_cast<uint32_t>(crc32(0, bytes.ptr(), static_cast<uInt>(payload_bytes)));
	memcpy(bytes_ptr, &checksum, sizeof(uint32_t));
	bytes_ptr += sizeof(uint32_t);

	DEV_ASSERT((bytes.ptrw() + bytes.size()) == bytes_ptr);
	return bytes;
}

String ShaderRD::shader_cache_user_dir;
String ShaderRD::shader_cache_res_dir;
bool ShaderRD::shader_cache_save_compressed = true;
bool ShaderRD::shader_cache_save_compressed_zstd = true;
bool ShaderRD::shader_cache_save_debug = true;

ShaderRD::~ShaderRD() {
	LocalVector<RID> remaining = version_owner.get_owned_list();
	if (remaining.size()) {
		ERR_PRINT(itos(remaining.size()) + " shaders of type " + name + " were never freed");
		for (const RID &version_rid : remaining) {
			version_free(version_rid);
		}
	}
}
