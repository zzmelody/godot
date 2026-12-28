/**************************************************************************/
/*  material_storage.h                                                    */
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

#include "core/templates/rid_owner.h"
#include "core/templates/self_list.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_server_types.h"
#include "servers/rendering/shader_compiler.h"
#include "servers/rendering/shader_language.h"
#include "servers/rendering/storage/material_storage.h"
#include "servers/rendering/storage/utilities.h"

struct Projection;
class ShaderRD;

namespace RendererRD {

class ParticlesStorage;
class NativeMaterialRecipeRoster;

class MaterialStorage : public RendererMaterialStorage {
	friend class ParticlesStorage;
	friend class ::RenderingDevice;
	friend class NativeMaterialRecipeRoster;
#ifdef TESTS_ENABLED
	friend class TestMaterialStorageNativeHoldAccess;
	friend class ::TestParticleP0DeviceAccess;
	struct NativeHoldTestTag {};
	explicit MaterialStorage(NativeHoldTestTag);
	bool native_hold_test_minimal = false;
#endif
public:
	enum ShaderType {
		SHADER_TYPE_2D,
		SHADER_TYPE_3D,
		SHADER_TYPE_PARTICLES,
		SHADER_TYPE_SKY,
		SHADER_TYPE_FOG,
		SHADER_TYPE_TEXTURE_BLIT,
		SHADER_TYPE_MAX
	};

	struct ShaderData {
		// Compiler observation only: not material/profile qualification or GPU readiness.
		// Consume under the original material selection lease; do not retain as authority.
		// Rejection facts for the finite current/reset opaque material recipe.
		// Zero means only that these compiler gates passed, never GPU qualification.
		enum NativeMaterialRecipeRejection : uint32_t {
			MATERIAL_RECIPE_VERTEX_WRITE = 1u << 0,
			MATERIAL_RECIPE_VERTEX_MODE = 1u << 1,
			MATERIAL_RECIPE_ALPHA = 1u << 2,
			MATERIAL_RECIPE_DISCARD = 1u << 3,
			MATERIAL_RECIPE_TIME = 1u << 4,
			MATERIAL_RECIPE_DEPTH_WRITE = 1u << 5,
			MATERIAL_RECIPE_CLIP_WRITE = 1u << 6,
			MATERIAL_RECIPE_DEPTH_MODE = 1u << 7,
			MATERIAL_RECIPE_FRAMEBUFFER_READ = 1u << 8,
			MATERIAL_RECIPE_STENCIL = 1u << 9,
			MATERIAL_RECIPE_WIREFRAME = 1u << 10,
			MATERIAL_RECIPE_CULL_SCOPE = 1u << 11,
		};
		struct NativeInstance192ShaderFeatures {
			ShaderRD *shader = nullptr;
			RID version;
			bool needs_inverse = false;
			// Exact compiler no-VERTEX/POSITION displacement fact under this Version.
			bool zero_displacement = false;
			uint32_t material_recipe_rejections = UINT32_MAX;
			uint32_t output_pass_mask = 0; // ExternalOutputConfig wire domain, CPU eligibility only.
		};

		enum BlendMode {
			BLEND_MODE_MIX,
			BLEND_MODE_ADD,
			BLEND_MODE_SUB,
			BLEND_MODE_MUL,
			BLEND_MODE_ALPHA_TO_COVERAGE,
			BLEND_MODE_PREMULTIPLIED_ALPHA,
			BLEND_MODE_DISABLED
		};

		String path;
		HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> uniforms;
		HashMap<StringName, HashMap<int, RID>> default_texture_params;

		virtual void set_path_hint(const String &p_hint);
		virtual void set_default_texture_parameter(const StringName &p_name, RID p_texture, int p_index);
		virtual Variant get_default_parameter(const StringName &p_parameter) const;
		virtual void get_shader_uniform_list(List<PropertyInfo> *p_param_list) const;
		virtual void get_instance_param_list(List<RendererMaterialStorage::InstanceShaderParam> *p_param_list) const;
		virtual bool is_parameter_texture(const StringName &p_param) const;

		virtual void set_code(const String &p_Code) = 0;
		virtual bool is_animated() const = 0;
		virtual bool casts_shadows() const = 0;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const = 0;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const = 0;
		virtual Error get_native_instance192_shader_features(NativeInstance192ShaderFeatures &r_features) const { return ERR_UNAVAILABLE; }
		virtual bool uses_screen_texture_backbuffer() const { return false; }
		virtual bool uses_depth_texture_backbuffer() const { return false; }

		virtual ~ShaderData() {}

		static RD::PipelineColorBlendState::Attachment blend_mode_to_blend_attachment(BlendMode p_mode);
		static bool blend_mode_uses_blend_alpha(BlendMode p_mode);
	};

	struct NativeMaterialSnapshot {
		RID shader, pipeline, uniform_set, uniform_buffer;
		uint32_t uniform_set_index = 0;
		Vector<uint8_t> uniform_bytes;
		Vector<RID> textures, samplers;
		uint64_t material_generation = 0;
		int32_t priority = 0;
	};
	// Explicit Core physical retention. No packet or Runtime authority is issued.
	// CPU selection only: no VA, descriptor, shader version or pipeline custody.
	class NativeSelectionLease {
		friend class NativeMaterialRecipeRoster;
		friend class MaterialStorage;
		MaterialStorage *owner = nullptr;
		RenderingDevice *device = nullptr;
		RID rid;
		uint64_t generation = 0;

	public:
		NativeSelectionLease() = default;
		NativeSelectionLease(const NativeSelectionLease &) = delete;
		NativeSelectionLease &operator=(const NativeSelectionLease &) = delete;
		~NativeSelectionLease() { CRASH_COND(owner); }
		bool is_active() const { return owner != nullptr; }
	};
	Error material_selection_acquire(RID p_rid, NativeSelectionLease &r_lease, uint64_t p_expected_generation);
	Error material_selection_release(NativeSelectionLease &r_lease);
	struct NativeSelectionShaderFeatures {
		RID material;
		uint64_t material_generation = 0;
		ShaderData::NativeInstance192ShaderFeatures compiled;
	};
	// Current compiler facts under an existing selection; not full qualification.
	// The returned pointers/version are borrowed only while that selection is held.
	Error material_selection_get_shader_features(const NativeSelectionLease &p_lease, NativeSelectionShaderFeatures &r_features) const;
	struct NativeSelectionShaderObservation {
		RID material;
		uint64_t material_generation = 0;
		RID shader_version;
		bool needs_inverse = false;
		bool zero_displacement = false;
		uint32_t material_recipe_rejections = UINT32_MAX;
		uint32_t output_pass_mask = 0;
	};
	// Pointer-free compiler observation under the same original held selection.
	// No new custody, profile qualification or GPU readiness is issued. The
	// version is an equality projection, never a stand-alone shader-use grant.
	// Every failure leaves r_observation unchanged.
	Error material_selection_get_shader_observation(const NativeSelectionLease &p_lease, NativeSelectionShaderObservation &r_observation) const;

	struct NativeMaterialRootPlan {
		NativeMaterialSnapshot snapshot;
		RID uniform_state_shader;
		uint64_t uniform_state_owner_generation = 0; // Observation, not callback authorization.
		Vector<RID> roots; // Exact RAW entries, before immutable closure deduplication.
	};
	// Read-only observation under this original selection, not a physical hold,
	// admission, callback origin or replayable permit. Caller must retain the
	// lease and revalidate before execution. The pipeline must ALREADY exist:
	// actual pipeline/set formats are checked; a future pipeline is refused.
	// Failure leaves r_plan unchanged. No shader/descriptor/pipeline is created.
	Error material_selection_get_native_hold_plan(const NativeSelectionLease &p_lease, RID p_shader, RID p_pipeline, RID p_uniform_set, NativeMaterialRootPlan &r_plan, uint32_t p_max_resources = 256) const;

	struct NativeMaterialFuturePipelinePlan {
		NativeMaterialRootPlan material; // Actual roots only; snapshot.pipeline is absent.
		RD::NativeProspectiveSymbol pipeline;
		Vector<RD::NativeProspectiveKey> roots; // Local future ordinal0 at raw entry1.
	};
	// Pure future-layout/root observation. One original typed future render node
	// depends on this exact ready shader; no RID, factory, hold or origin exists.
	// Core must relocate ordinal0 by the actual factory identity, not descriptor
	// equality, when combining groups. Full admission/revalidation is separate.
	Error material_selection_get_future_pipeline_hold_plan(const NativeSelectionLease &p_lease, RID p_shader, RID p_uniform_set, NativeMaterialFuturePipelinePlan &r_plan, uint32_t p_max_resources = 256) const;

	// Source retention before quote only. No pipeline, VA, shader compilation,
	// descriptor creation, accepted request or Material qualification is issued.
	class NativeRecipeSource {
		friend class NativeMaterialRecipeRoster;
		friend class MaterialStorage;
		MaterialStorage *owner = nullptr;
		NativeSelectionLease selection;
		RD::NativeImmutableHold physical;
		NativeMaterialFuturePipelinePlan plan;
		uint64_t input_mask = 0;
		RD::ShaderReflection layout;
		Vector<RD::Uniform> uniform_sources;
		uint32_t borrowed_closure_nodes = 0, material_future_closure_nodes = 0;

	public:
		NativeRecipeSource() = default;
		NativeRecipeSource(const NativeRecipeSource &) = delete;
		NativeRecipeSource &operator=(const NativeRecipeSource &) = delete;
		~NativeRecipeSource() { CRASH_COND(owner); }
		bool is_active() const { return owner != nullptr; }
		bool is_valid() const { return owner && physical.is_valid(); }
		const NativeMaterialFuturePipelinePlan &get_plan() const { return plan; }
		uint64_t get_input_mask() const { return is_valid() ? input_mask : 0; }
		const RD::ShaderReflection &get_layout() const { return layout; }
		const Vector<RD::Uniform> &get_uniform_sources() const { return uniform_sources; }
		uint32_t get_borrowed_closure_nodes() const { return is_valid() ? borrowed_closure_nodes : 0; }
		uint32_t get_material_future_closure_nodes() const { return is_valid() ? material_future_closure_nodes : 0; }
	};
	Error material_recipe_source_acquire(RID p_material, NativeRecipeSource &r_source, uint32_t p_max_resources = 256, uint32_t p_allowed_rejections = 0);
	Error material_recipe_source_release(NativeRecipeSource &r_source);
	Error material_prepare_native_qualification(RID p_material);
	Error material_settle_native_uploads(RID p_material);

	class NativeMaterialHold {
		bool physical_transferred = false, metadata_returned = false, metadata_return_active = false;
		friend class MaterialStorage;
		RenderingDevice *device = nullptr;
		RID material;
		RenderingDevice::NativeImmutableHold native;
		NativeMaterialSnapshot snapshot;

	public:
		NativeMaterialHold() = default;
		NativeMaterialHold(const NativeMaterialHold &) = delete;
		NativeMaterialHold &operator=(const NativeMaterialHold &) = delete;
		~NativeMaterialHold() { CRASH_COND(device); }
		bool is_active() const { return device != nullptr; }
		bool is_valid() const { return native.is_valid(); }
		const NativeMaterialSnapshot &get_snapshot() const { return snapshot; }
	};
	struct MaterialData {
		RID get_material_rid() const { return self; }
		// Original backend chooses its actual normal opaque Instance192 variant.
		// Refusal leaves all outputs unchanged; no compilation is requested.
		virtual uint32_t get_native_recipe_backend() const { return 0; }
		virtual Error get_native_recipe_shader_if_ready(RID &r_shader, uint64_t &r_mask, RID &r_set, uint32_t p_allowed_rejections = 0) const { return ERR_UNAVAILABLE; }
		uint64_t generation = 0;
		Vector<RendererRD::TextureStorage::RenderTarget *> render_target_cache;
		bool has_only_immutable_textures() const;
		void update_uniform_buffer(const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, const uint32_t *p_uniform_offsets, const HashMap<StringName, Variant> &p_parameters, uint8_t *p_buffer, uint32_t p_buffer_size, bool p_use_linear_color);
		void update_textures(const HashMap<StringName, Variant> &p_parameters, const HashMap<StringName, HashMap<int, RID>> &p_default_textures, const Vector<ShaderCompiler::GeneratedCode::Texture> &p_texture_uniforms, RID *p_textures, bool p_use_linear_color, bool p_3d_material);
		void set_as_used();
		RID get_default_texture_id(ShaderLanguage::DataType p_type, ShaderLanguage::ShaderNode::Uniform::Hint p_hint);

		virtual void set_render_priority(int p_priority) = 0;
		virtual void set_next_pass(RID p_pass) = 0;
		uint8_t postfx_translucency_stage = 0; // 0=auto, 1=main, 2=after_dof
		float postfx_reactive = -1.0f; // <0 unset, 0..1 explicit reactive
		bool postfx_motion_vectors = false;
		virtual bool update_parameters(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty) = 0;
		virtual bool update_retained_env_ubo(const HashMap<StringName, Variant> &p_parameters) { return false; }
		virtual ~MaterialData();

		//to be used internally by update_parameters, in the most common configuration of material parameters
		bool update_parameters_uniform_set(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty, const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, const uint32_t *p_uniform_offsets, const Vector<ShaderCompiler::GeneratedCode::Texture> &p_texture_uniforms, const HashMap<StringName, HashMap<int, RID>> &p_default_texture_params, uint32_t p_ubo_size, RID &r_uniform_set, RID p_shader, uint32_t p_shader_uniform_set, bool p_use_linear_color, bool p_3d_material);
		bool update_retained_env_uniform_buffer(const HashMap<StringName, Variant> &p_parameters, const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, const uint32_t *p_uniform_offsets, uint32_t p_ubo_size, bool p_use_linear_color);
		void free_parameters_uniform_set(RID p_uniform_set);

	protected:
		void mark_update_retry_pending() { update_retry_pending = true; }

	private:
		friend class MaterialStorage;
#ifdef TESTS_ENABLED
		friend class TestMaterialStorageNativeHoldAccess;
#endif

		struct NativeUniformSetState {
			uint64_t owner_generation = 0;
			RID uniform_set, shader, uniform_buffer;
			uint32_t uniform_set_index = 0;
			Vector<uint8_t> uniform_bytes;
			Vector<RID> textures;
			Vector<RD::Uniform> uniform_sources; // Original builder list for this exact set incarnation.
			bool supported = false;
		};
		NativeUniformSetState native_uniform_sets[2];
		bool native_immutable_busy() const;
		// A failed RD allocation/upload must remain retryable on the next queue turn.
		bool update_retry_pending = false;
		bool update_uniform_set_changed = false;
		bool preparing_native_qualification = false;
		RID self;
		List<RID>::Element *global_buffer_E = nullptr;
		List<RID>::Element *global_texture_E = nullptr;
		uint64_t global_textures_pass = 0;
		HashMap<StringName, uint64_t> used_global_textures;

		//internally by update_parameters_uniform_set
		Vector<uint8_t> ubo_data[2]; // 0: linear buffer; 1: sRGB buffer.
		RID uniform_buffer[2]; // 0: linear buffer; 1: sRGB buffer.
		Vector<RID> texture_cache;
	};

	struct Samplers {
		RID rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_MAX][RSE::CANVAS_ITEM_TEXTURE_REPEAT_MAX];
		float mipmap_bias = 0.0f;
		bool use_nearest_mipmap_filter = false;
		int anisotropic_filtering_level = 2;

		_FORCE_INLINE_ RID get_sampler(RSE::CanvasItemTextureFilter p_filter, RSE::CanvasItemTextureRepeat p_repeat) const {
			return rids[p_filter][p_repeat];
		}

		template <typename Collection>
		void append_uniforms(Collection &p_uniforms, int p_first_index) const;
		bool is_valid() const;
		bool is_null() const;
	};

	/* Texture Blit Shader */

	struct TexBlitShaderData : public ShaderData {
		bool valid;
		RID version;

		PipelineCacheRD pipelines[4];
		Vector<ShaderCompiler::GeneratedCode::Texture> texture_uniforms;

		Vector<uint32_t> ubo_offsets;
		uint32_t ubo_size;

		String code;

		BlendMode blend_mode;

		virtual void set_code(const String &p_Code);
		virtual bool is_animated() const;
		virtual bool casts_shadows() const;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const;

		TexBlitShaderData();
		virtual ~TexBlitShaderData();
	};

	ShaderData *_create_tex_blit_shader_func();
	static MaterialStorage::ShaderData *_create_tex_blit_shader_funcs() {
		return get_singleton()->_create_tex_blit_shader_func();
	}

	struct TexBlitMaterialData : public MaterialData {
		TexBlitShaderData *shader_data = nullptr;
		RID uniform_set;
		bool uniform_set_updated;

		virtual void set_render_priority(int p_priority) {}
		virtual void set_next_pass(RID p_pass) {}
		virtual bool update_parameters(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty);
		virtual ~TexBlitMaterialData();
	};

	MaterialData *_create_tex_blit_material_func(ShaderData *p_shader);
	static MaterialStorage::MaterialData *_create_tex_blit_material_funcs(MaterialStorage::ShaderData *p_shader) {
		return get_singleton()->_create_tex_blit_material_func(static_cast<TexBlitShaderData *>(p_shader));
	}

private:
	static MaterialStorage *singleton;

	/* Samplers */

	Samplers default_samplers;

	/* Buffers */

	RID quad_index_buffer;
	RID quad_index_array;

	/* GLOBAL SHADER UNIFORM API */

	struct GlobalShaderUniforms {
		enum {
			BUFFER_DIRTY_REGION_SIZE = 1024
		};
		struct Variable {
			HashSet<RID> texture_materials; // materials using this

			RSE::GlobalShaderParameterType type;
			Variant value;
			Variant override;
			int32_t buffer_index; //for vectors
			int32_t buffer_elements; //for vectors
		};

		HashMap<StringName, Variable> variables;

		struct Value {
			float x;
			float y;
			float z;
			float w;
		};

		struct ValueInt {
			int32_t x;
			int32_t y;
			int32_t z;
			int32_t w;
		};

		struct ValueUInt {
			uint32_t x;
			uint32_t y;
			uint32_t z;
			uint32_t w;
		};

		struct ValueUsage {
			uint32_t elements = 0;
		};

		List<RID> materials_using_buffer;
		List<RID> materials_using_texture;

		RID buffer;
		Value *buffer_values = nullptr;
		ValueUsage *buffer_usage = nullptr;
		bool *buffer_dirty_regions = nullptr;
		uint32_t buffer_dirty_region_count = 0;

		uint32_t buffer_size;

		bool must_update_texture_materials = false;
		bool must_update_buffer_materials = false;

		HashMap<RID, int32_t> instance_buffer_pos;
	} global_shader_uniforms;

	int32_t _global_shader_uniform_allocate(uint32_t p_elements);
	void _global_shader_uniform_store_in_buffer(int32_t p_index, RSE::GlobalShaderParameterType p_type, const Variant &p_value);
	void _global_shader_uniform_mark_buffer_dirty(int32_t p_index, int32_t p_elements);

	/* SHADER API */

	struct Material;

	struct Shader {
		uint32_t selection_holds = 0;
		Mutex *mutex = nullptr;
		ShaderData *data = nullptr;
		String code;
		String path_hint;
		ShaderType type;
		HashMap<StringName, HashMap<int, RID>> default_texture_parameter;
		HashSet<Material *> owners;
		bool embedded = false;
	};

	typedef ShaderData *(*ShaderDataRequestFunction)();
	ShaderDataRequestFunction shader_data_request_func[SHADER_TYPE_MAX];

	mutable RID_Owner<Shader, true> shader_owner;
	HashSet<RID> embedded_set;
	Mutex embedded_set_mutex;
	Shader *get_shader(RID p_rid) { return shader_owner.get_or_null(p_rid); }

	/* MATERIAL API */

	typedef MaterialData *(*MaterialDataRequestFunction)(ShaderData *);

	struct Material {
		RID self;
		uint64_t generation = 1;
		uint32_t native_immutable_holds = 0;
		uint32_t selection_holds = 0;
		MaterialData *data = nullptr;
		Shader *shader = nullptr;
		//shortcut to shader data and type
		ShaderType shader_type = SHADER_TYPE_MAX;
		uint32_t shader_id = 0;
		bool uniform_dirty = false;
		bool texture_dirty = false;
		HashMap<StringName, Variant> params;
		int32_t priority = 0;
		RID next_pass;
		uint8_t postfx_translucency_stage = 0;
		float postfx_reactive = -1.0f;
		bool postfx_motion_vectors = false;
		SelfList<Material> update_element;

		Dependency dependency;

		Material() :
				update_element(this) {}
	};

	MaterialDataRequestFunction material_data_request_func[SHADER_TYPE_MAX];
	mutable RID_Owner<Material, true> material_owner;
	Material *get_material(RID p_rid) { return material_owner.get_or_null(p_rid); }
	static bool _shader_affects_gi(const Shader *p_shader);
	bool _material_affects_gi(const Material *p_material) const;

	SelfList<Material>::List material_update_list;
	Mutex material_update_list_mutex;

	static void _material_uniform_set_erased(void *p_material);
	static bool _shader_native_immutable_busy(const Shader *p_shader);
	void _material_set_shader(RID p_material, RID p_shader, bool p_freeing);

public:
	static MaterialStorage *get_singleton();

private:
	Error _material_selection_native_hold_plan_ready(const NativeSelectionLease &p_lease) const;
	Error _material_native_hold_plan(RID p_material, RID p_shader, RID p_pipeline, RID p_uniform_set, NativeMaterialRootPlan &r_plan, uint32_t p_max_resources, uint64_t p_expected_generation, bool p_future_pipeline = false) const;

	// Only synchronous original Core group capture may borrow this address.
	// Core must move the actual hold, never save a wrapper pointer or clone RIDs.
	static bool _native_hold_callback_is_owned(RID, uint64_t, RD::InvalidationCallback, void *, RID);
	static RD::NativeImmutableHold *_native_hold_transfer_source(NativeMaterialHold &);
	static Error _native_hold_mark_transferred(NativeMaterialHold &);
	static Error _native_hold_begin_return(NativeMaterialHold &);
	static Error _native_hold_finish_return(NativeMaterialHold &);

public:
	Error material_native_hold_acquire(RID p_material, RID p_shader, RID p_pipeline, RID p_uniform_set, NativeMaterialHold &r_hold, uint32_t p_max_resources = 256, uint64_t p_expected_generation = 0, const NativeMaterialFuturePipelinePlan *p_expected_future = nullptr);
	static Error material_native_hold_release(NativeMaterialHold &r_hold);

	MaterialStorage();
	virtual ~MaterialStorage();

	bool free(RID p_rid);

	/* Helpers */

	static _FORCE_INLINE_ void store_transform(const Transform3D &p_mtx, float *p_array) {
		p_array[0] = p_mtx.basis.rows[0][0];
		p_array[1] = p_mtx.basis.rows[1][0];
		p_array[2] = p_mtx.basis.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.basis.rows[0][1];
		p_array[5] = p_mtx.basis.rows[1][1];
		p_array[6] = p_mtx.basis.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.basis.rows[0][2];
		p_array[9] = p_mtx.basis.rows[1][2];
		p_array[10] = p_mtx.basis.rows[2][2];
		p_array[11] = 0;
		p_array[12] = p_mtx.origin.x;
		p_array[13] = p_mtx.origin.y;
		p_array[14] = p_mtx.origin.z;
		p_array[15] = 1;
	}

	static _FORCE_INLINE_ void store_basis_3x4(const Basis &p_mtx, float *p_array) {
		p_array[0] = p_mtx.rows[0][0];
		p_array[1] = p_mtx.rows[1][0];
		p_array[2] = p_mtx.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.rows[0][1];
		p_array[5] = p_mtx.rows[1][1];
		p_array[6] = p_mtx.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.rows[0][2];
		p_array[9] = p_mtx.rows[1][2];
		p_array[10] = p_mtx.rows[2][2];
		p_array[11] = 0;
	}

	static _FORCE_INLINE_ void store_transform_3x3(const Basis &p_mtx, float *p_array) {
		p_array[0] = p_mtx.rows[0][0];
		p_array[1] = p_mtx.rows[1][0];
		p_array[2] = p_mtx.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.rows[0][1];
		p_array[5] = p_mtx.rows[1][1];
		p_array[6] = p_mtx.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.rows[0][2];
		p_array[9] = p_mtx.rows[1][2];
		p_array[10] = p_mtx.rows[2][2];
		p_array[11] = 0;
	}

	static _FORCE_INLINE_ void store_transform_transposed_3x4(const Transform3D &p_mtx, float *p_array) {
		p_array[0] = p_mtx.basis.rows[0][0];
		p_array[1] = p_mtx.basis.rows[0][1];
		p_array[2] = p_mtx.basis.rows[0][2];
		p_array[3] = p_mtx.origin.x;
		p_array[4] = p_mtx.basis.rows[1][0];
		p_array[5] = p_mtx.basis.rows[1][1];
		p_array[6] = p_mtx.basis.rows[1][2];
		p_array[7] = p_mtx.origin.y;
		p_array[8] = p_mtx.basis.rows[2][0];
		p_array[9] = p_mtx.basis.rows[2][1];
		p_array[10] = p_mtx.basis.rows[2][2];
		p_array[11] = p_mtx.origin.z;
	}

	static _FORCE_INLINE_ void store_camera(const Projection &p_mtx, float *p_array) {
		for (int i = 0; i < 4; i++) {
			for (int j = 0; j < 4; j++) {
				p_array[i * 4 + j] = p_mtx.columns[i][j];
			}
		}
	}

	static _FORCE_INLINE_ void store_soft_shadow_kernel(const float *p_kernel, float *p_array) {
		for (int i = 0; i < 128; i++) {
			p_array[i] = p_kernel[i];
		}
	}

	// http://andrewthall.org/papers/df64_qf128.pdf
#ifdef REAL_T_IS_DOUBLE
	static _FORCE_INLINE_ void split_double(double a, float *a_hi, float *a_lo) {
		const double SPLITTER = (1 << 29) + 1;
		double t = a * SPLITTER;
		double t_hi = t - (t - a);
		double t_lo = a - t_hi;
		*a_hi = (float)t_hi;
		*a_lo = (float)t_lo;
	}
#endif

	/* Samplers */

	Samplers samplers_rd_allocate(float p_mipmap_bias = 0.0f, RSE::ViewportAnisotropicFiltering anisotropic_filtering_level = RSE::ViewportAnisotropicFiltering::VIEWPORT_ANISOTROPY_4X, bool p_anisotropic_mipmaps = false) const;
	void samplers_rd_free(Samplers &p_samplers) const;

	_FORCE_INLINE_ RID sampler_rd_get_default(RSE::CanvasItemTextureFilter p_filter, RSE::CanvasItemTextureRepeat p_repeat) {
		return default_samplers.get_sampler(p_filter, p_repeat);
	}

	_FORCE_INLINE_ const Samplers &samplers_rd_get_default() const {
		return default_samplers;
	}

	/* Buffers */

	RID get_quad_index_array() { return quad_index_array; }

	/* GLOBAL SHADER UNIFORM API */

	void _update_global_shader_uniforms();

	virtual void global_shader_parameter_add(const StringName &p_name, RSE::GlobalShaderParameterType p_type, const Variant &p_value) override;
	virtual void global_shader_parameter_remove(const StringName &p_name) override;
	virtual Vector<StringName> global_shader_parameter_get_list() const override;

	virtual void global_shader_parameter_set(const StringName &p_name, const Variant &p_value) override;
	virtual void global_shader_parameter_set_override(const StringName &p_name, const Variant &p_value) override;
	virtual Variant global_shader_parameter_get(const StringName &p_name) const override;
	virtual RSE::GlobalShaderParameterType global_shader_parameter_get_type(const StringName &p_name) const override;
	RSE::GlobalShaderParameterType global_shader_parameter_get_type_internal(const StringName &p_name) const;

	virtual void global_shader_parameters_load_settings(bool p_load_textures = true) override;
	virtual void global_shader_parameters_clear() override;

	virtual int32_t global_shader_parameters_instance_allocate(RID p_instance) override;
	virtual void global_shader_parameters_instance_free(RID p_instance) override;
	virtual void global_shader_parameters_instance_update(RID p_instance, int p_index, const Variant &p_value, int p_flags_count = 0) override;

	RID global_shader_uniforms_get_storage_buffer() const;

	/* SHADER API */

	bool owns_shader(RID p_rid) { return shader_owner.owns(p_rid); }

	virtual RID shader_allocate() override;
	virtual void shader_initialize(RID p_shader, bool p_embedded = true) override;
	virtual void shader_free(RID p_rid) override;

	virtual void shader_set_code(RID p_shader, const String &p_code) override;
	virtual void shader_set_path_hint(RID p_shader, const String &p_path) override;
	virtual String shader_get_code(RID p_shader) const override;
	virtual void get_shader_parameter_list(RID p_shader, List<PropertyInfo> *p_param_list) const override;

	virtual void shader_set_default_texture_parameter(RID p_shader, const StringName &p_name, RID p_texture, int p_index) override;
	virtual RID shader_get_default_texture_parameter(RID p_shader, const StringName &p_name, int p_index) const override;
	virtual Variant shader_get_parameter_default(RID p_shader, const StringName &p_param) const override;
	void shader_set_data_request_function(ShaderType p_shader_type, ShaderDataRequestFunction p_function);
	ShaderData *shader_get_data(RID p_shader) const;
	_FORCE_INLINE_ ShaderData *shader_get_data(RID p_shader, ShaderType p_type) const {
		const Shader *shader = shader_owner.get_or_null(p_shader);
		return shader && shader->type == p_type ? shader->data : nullptr;
	}

	virtual RenderingServerTypes::ShaderNativeSourceCode shader_get_native_source_code(RID p_shader) const override;
	virtual void shader_embedded_set_lock() override;
	virtual const HashSet<RID> &shader_embedded_set_get() const override;
	virtual void shader_embedded_set_unlock() override;

	/* MATERIAL API */

	bool owns_material(RID p_rid) { return material_owner.owns(p_rid); }
	virtual bool material_exists(RID p_material) override { return material_owner.owns(p_material); }

	void _material_queue_update(Material *material, bool p_uniform, bool p_texture);
	void _update_queued_materials();

	virtual RID material_allocate() override;
	virtual void material_initialize(RID p_material) override;
	virtual void material_free(RID p_rid) override;

	virtual void material_set_shader(RID p_material, RID p_shader) override;
	ShaderData *material_get_shader_data(RID p_material);

	virtual void material_set_param(RID p_material, const StringName &p_param, const Variant &p_value) override;
	virtual Variant material_get_param(RID p_material, const StringName &p_param) const override;

	virtual void material_set_next_pass(RID p_material, RID p_next_material) override;
	virtual void material_set_render_priority(RID p_material, int priority) override;
	virtual void material_set_postfx_hints(RID p_material, int p_translucency_stage, float p_reactive, bool p_motion_vectors) override;
	virtual Dictionary material_get_postfx_hints(RID p_material) const override;
	uint64_t material_get_generation(RID p_material) const;
	// Borrowed only for synchronous render-thread preparation; no source admission or lifetime grant.
	Error material_get_native_preparation_data(RID p_material, uint64_t p_expected_generation, MaterialData *&r_data);

	virtual bool material_is_animated(RID p_material) override;
	virtual bool material_casts_shadows(RID p_material) override;
	virtual bool material_affects_gi(RID p_material) const override;
	virtual RSE::CullMode material_get_cull_mode(RID p_material) const override;

	virtual void material_get_instance_shader_parameters(RID p_material, List<InstanceShaderParam> *r_parameters) override;

	virtual void material_update_dependency(RID p_material, DependencyTracker *p_instance) override;

	void material_set_data_request_function(ShaderType p_shader_type, MaterialDataRequestFunction p_function);
	MaterialDataRequestFunction material_get_data_request_function(ShaderType p_shader_type);

	_FORCE_INLINE_ uint32_t material_get_shader_id(RID p_material) {
		Material *material = material_owner.get_or_null(p_material);
		return material->shader_id;
	}

	_FORCE_INLINE_ MaterialData *material_get_data(RID p_material, ShaderType p_shader_type) {
		Material *material = material_owner.get_or_null(p_material);
		if (!material || material->shader_type != p_shader_type) {
			return nullptr;
		} else {
			return material->data;
		}
	}
};

} // namespace RendererRD
