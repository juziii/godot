/**************************************************************************/
/*  gpu_scene_storage.h                                             */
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

#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid_owner.h"
#include "servers/rendering/instance_uniforms.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/gpu_scene_scatter.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/gpu_scene_unpack_surface.glsl.gen.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_enums.h"

namespace RendererRD {

class GPUSceneStorage {
public:
	enum InstanceFlags : uint32_t {
		INSTANCE_FLAG_VISIBLE = 1u << 0,
		INSTANCE_FLAG_CAST_SHADOW = 1u << 1,
		INSTANCE_FLAG_SHADOW_ONLY = 1u << 2,
		INSTANCE_FLAG_MIRRORED = 1u << 3,
		INSTANCE_FLAG_NON_UNIFORM_SCALE = 1u << 4,
	};

	struct StaticGeometryChunkGPU {
		uint32_t first_index = 0;
		uint32_t index_count = 0;
		uint32_t vertex_offset = 0;
		float lod_error = 0.0f;
	};
	static_assert(sizeof(StaticGeometryChunkGPU) == 16);

	struct SurfaceGroupGPU {
		uint32_t first_chunk = 0;
		uint32_t chunk_count = 0;
		uint32_t valid = 0;
		uint32_t pad0 = 0;
		float local_center[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float local_extent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	};
	static_assert(sizeof(SurfaceGroupGPU) == 48);

	struct GPUSceneInstancePatch {
		float xform_row0[4];
		float xform_row1[4];
		float xform_row2[4];
		float color[4];
		float custom[4];
		float world_sphere[4];
		uint32_t meta[4];  // handle, surface_group_id, bucket_id, layer_mask
		uint32_t state[4]; // flags, reset_prev, reserved0, reserved1
	};
	static_assert(sizeof(GPUSceneInstancePatch) == 128);

	struct GPUSceneInstanceGPU {
		float xform_row0[4];
		float xform_row1[4];
		float xform_row2[4];
		float prev_row0[4];
		float prev_row1[4];
		float prev_row2[4];
		float color[4];
		float custom[4];
		float world_sphere[4];
		uint32_t ids[4]; // surface_group_id, bucket_id, layer_mask, flags
	};
	static_assert(sizeof(GPUSceneInstanceGPU) == 160);

	struct InstanceTrack {
		int32_t bucket_id = -1;
		uint32_t flags = 0;
		Vector3 sphere_center;
		float sphere_radius = 0.0f;
	};

	struct GPUSceneBucket {
		bool active = false;
		RID bucket_rid;
		RID material;
		bool mirrored = false;
		uint32_t layers = 1;
		RSE::ShadowCastingSetting cast_shadow = RSE::SHADOW_CASTING_SETTING_ON;
		bool uses_non_uniform_scale = false;
		uint32_t instance_count_estimate = 0;
		uint32_t visible_instance_count = 0;
		uint32_t shadow_instance_count = 0;
		AABB main_world_bounds;
		bool has_main_bounds = false;
		AABB shadow_world_bounds;
		bool has_shadow_bounds = false;
		InstanceUniforms uniforms;
	};

	struct SurfaceGroup {
		bool valid = false;
		RID source_mesh;
		int source_surface = 0;
		uint32_t first_chunk = 0;
		uint32_t chunk_count = 0;
		AABB local_aabb;
	};

	struct GPUScene {
		bool initialized = false;
		RID scenario;
		bool enabled = true;
		float main_lod_error_px = 1.5f;
		float shadow_lod_error_px = 4.0f;
		float main_min_screen_radius_px = 0.0f;
		float shadow_min_screen_radius_px = 0.0f;

		LocalVector<SurfaceGroup> surface_groups;
		LocalVector<SurfaceGroupGPU> surface_groups_gpu;
		LocalVector<StaticGeometryChunkGPU> chunks_gpu;
		bool geometry_tables_dirty = false;
		RID surface_groups_buffer;
		uint32_t surface_groups_capacity = 0;
		RID chunks_buffer;
		uint32_t chunks_capacity = 0;

		LocalVector<GPUSceneBucket> buckets;
		LocalVector<InstanceTrack> instance_tracks;
		bool bucket_bounds_dirty = false;

		RID instances_buffer;
		uint32_t instance_capacity = 0;
		uint32_t active_instance_hwm = 0; // Highest handle + 1 ever written.

		RID patch_staging_buffer;
		uint32_t patch_staging_capacity = 0;
		RID commit_handles_buffer;
		uint32_t commit_handles_capacity = 0;

		LocalVector<GPUSceneInstancePatch> pending_patches;
		LocalVector<uint32_t> prev_moved_handles;
	};

private:
	struct GPUSceneBucketTag {};

	struct VertexArrayKey {
		uint64_t input_mask = 0;
		bool input_motion_vectors = false;
		bool operator==(const VertexArrayKey &p_other) const {
			return input_mask == p_other.input_mask && input_motion_vectors == p_other.input_motion_vectors;
		}
		static uint32_t hash(const VertexArrayKey &p_key) {
			uint64_t h = hash_murmur3_one_64(p_key.input_mask);
			h = hash_murmur3_one_32(p_key.input_motion_vectors ? 1u : 0u, h);
			return hash_fmix32(uint32_t(h ^ (h >> 32)));
		}
	};

	struct CachedVertexArray {
		RD::VertexFormatID vertex_format = RD::INVALID_FORMAT_ID;
		RID vertex_array;
	};

	struct UnpackPushConstant {
		float aabb_pos_and_flags[4];
		float aabb_size_and_pad[4];
		float uv_scale[4];
		uint32_t pos_stride_words;
		uint32_t norm_offset_words;
		uint32_t norm_stride_words;
		uint32_t attrib_stride_words;
		uint32_t color_word_ofs;
		uint32_t uv_word_ofs;
		uint32_t uv2_word_ofs;
		uint32_t dst_vertex_offset;
		uint32_t count;
		uint32_t dst_first_index;
		uint32_t reserved0;
		uint32_t reserved1;
	};
	static_assert(sizeof(UnpackPushConstant) == 96);

	struct ScatterPushConstant {
		uint32_t count;
		uint32_t pad0;
		uint32_t pad1;
		uint32_t pad2;
	};
	static_assert(sizeof(ScatterPushConstant) == 16);

	enum UnpackMode {
		UNPACK_MODE_VERTICES = 0,
		UNPACK_MODE_INDICES_16 = 1,
		UNPACK_MODE_INDICES_32 = 2,
		UNPACK_MODE_GENERATE_INDICES = 3,
		UNPACK_MODE_MAX = 4,
	};

	enum ScatterMode {
		SCATTER_MODE_PATCHES = 0,
		SCATTER_MODE_COMMIT_PREV = 1,
		SCATTER_MODE_MAX = 2,
	};

	static GPUSceneStorage *singleton;

	bool supported = false;
	bool resources_initialized = false;

	mutable RID_Owner<GPUScene, true> scene_owner;
	RID_Owner<GPUSceneBucketTag> bucket_rid_owner;
	LocalVector<RID> active_scene_rids;

	// Unified MegaPool buffers
	uint32_t mega_vertex_capacity = 0;
	uint32_t mega_vertex_used = 0;
	RID mega_pos_buffer;
	RID mega_norm_tan_buffer;
	RID mega_color_buffer;
	RID mega_uv_buffer;
	RID mega_uv2_buffer;

	uint32_t mega_index_capacity = 0;
	uint32_t mega_index_used = 0;
	RID mega_index_buffer;
	RID mega_index_array;

	RID default_zero_vb;
	RID default_dummy_ssbo;

	HashMap<VertexArrayKey, CachedVertexArray, VertexArrayKey> vertex_array_cache;

	GpuSceneUnpackSurfaceShaderRD unpack_shader;
	RID unpack_shader_version;
	RID unpack_pipelines[UNPACK_MODE_MAX];

	GpuSceneScatterShaderRD scatter_shader;
	RID scatter_shader_version;
	RID scatter_pipelines[SCATTER_MODE_MAX];

	void _ensure_global_resources();
	void _release_global_mega_pool();
	void _clear_vertex_array_cache();
	void _ensure_mega_vertex_capacity(uint32_t p_needed_vertices);
	void _ensure_mega_index_capacity(uint32_t p_needed_indices);
	void _resize_storage_buffer(RID &r_buffer, uint32_t &r_old_bytes, uint32_t p_new_bytes, bool p_indirect = false);
	void _ensure_scene_instance_capacity(GPUScene *p_scene, uint32_t p_needed_instances);
	void _track_instance(GPUScene *p_scene, uint32_t p_handle, int32_t p_new_bucket_id, uint32_t p_flags, const Vector3 &p_sphere_center, float p_sphere_radius);
	void _flush_scene_geometry_tables(GPUScene *p_scene);

public:
	static GPUSceneStorage *get_singleton() { return singleton; }

	GPUSceneStorage();
	~GPUSceneStorage();

	bool is_supported() const { return supported; }

	RID gpu_scene_allocate();
	void gpu_scene_initialize(RID p_scene);
	bool free(RID p_rid);

	void gpu_scene_set_scenario(RID p_scene, RID p_scenario);
	void gpu_scene_set_enabled(RID p_scene, bool p_enabled);
	void gpu_scene_set_lod_bias(RID p_scene, float p_main_error_px, float p_shadow_error_px);
	void gpu_scene_set_min_screen_radius(RID p_scene, float p_main_min_px, float p_shadow_min_px);
	void gpu_scene_bind_mesh_surface(RID p_scene, int p_surface_group_id, RID p_mesh, int p_surface);
	void gpu_scene_create_bucket(RID p_scene, int p_bucket_id, RID p_material, bool p_mirrored, uint32_t p_layers, int p_cast_shadow, bool p_non_uniform_scale);
	void gpu_scene_destroy_bucket(RID p_scene, int p_bucket_id);
	void gpu_scene_set_bucket_material(RID p_scene, int p_bucket_id, RID p_material);
	void gpu_scene_set_bucket_shader_parameter(RID p_scene, int p_bucket_id, const StringName &p_param, const Variant &p_value);
	void gpu_scene_update_instances_packed(RID p_scene, const PackedByteArray &p_packed_patches);
	void gpu_scene_free_instances(RID p_scene, const PackedInt32Array &p_handles);

	void flush_pending_updates();
	void ensure_bucket_bounds_fresh(GPUScene *p_scene);
	void get_scenes_for_scenario(RID p_scenario, LocalVector<GPUScene *> &r_scenes);
	void get_vertex_array_and_format(uint64_t p_input_mask, bool p_input_motion_vectors, RID &r_vertex_array, RD::VertexFormatID &r_vertex_format);
	RID get_mega_index_array() const { return mega_index_array; }
	RID get_default_dummy_ssbo() const { return default_dummy_ssbo; }
};

} // namespace RendererRD
