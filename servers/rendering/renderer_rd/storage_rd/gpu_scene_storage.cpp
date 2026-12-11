/**************************************************************************/
/*  gpu_scene_storage.cpp                                           */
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

#include "gpu_scene_storage.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_server_globals.h"

namespace RendererRD {

enum {
	UNPACK_FLAG_COMPRESSED = 1u << 0,
	UNPACK_FLAG_HAS_NORMAL = 1u << 1,
	UNPACK_FLAG_HAS_TANGENT = 1u << 2,
	UNPACK_FLAG_HAS_COLOR = 1u << 3,
	UNPACK_FLAG_HAS_UV = 1u << 4,
	UNPACK_FLAG_HAS_UV2 = 1u << 5,
};

GPUSceneStorage *GPUSceneStorage::singleton = nullptr;

GPUSceneStorage::GPUSceneStorage() {
	singleton = this;
	RD *rd = RD::get_singleton();
	supported = rd != nullptr && rd->has_feature(RD::SUPPORTS_DRAW_INDIRECT_COUNT) && rd->has_feature(RD::SUPPORTS_HALF_FLOAT);
}

GPUSceneStorage::~GPUSceneStorage() {
	for (const RID &scene_rid : active_scene_rids) {
		GPUScene *scene = scene_owner.get_or_null(scene_rid);
		if (scene == nullptr) {
			continue;
		}
		for (GPUSceneBucket &bucket : scene->buckets) {
			if (bucket.active && bucket.bucket_rid.is_valid()) {
				bucket.uniforms.free(bucket.bucket_rid);
				bucket_rid_owner.free(bucket.bucket_rid);
			}
		}
		RD *rd = RD::get_singleton();
		if (rd != nullptr) {
			if (scene->surface_groups_buffer.is_valid()) {
				rd->free_rid(scene->surface_groups_buffer);
			}
			if (scene->chunks_buffer.is_valid()) {
				rd->free_rid(scene->chunks_buffer);
			}
			if (scene->instances_buffer.is_valid()) {
				rd->free_rid(scene->instances_buffer);
			}
			if (scene->patch_staging_buffer.is_valid()) {
				rd->free_rid(scene->patch_staging_buffer);
			}
			if (scene->commit_handles_buffer.is_valid()) {
				rd->free_rid(scene->commit_handles_buffer);
			}
		}
		scene_owner.free(scene_rid);
	}
	active_scene_rids.clear();

	_release_global_mega_pool();

	RD *rd = RD::get_singleton();
	if (rd != nullptr && resources_initialized) {
		if (default_zero_vb.is_valid()) {
			rd->free_rid(default_zero_vb);
		}
		if (default_dummy_ssbo.is_valid()) {
			rd->free_rid(default_dummy_ssbo);
		}
		for (int i = 0; i < UNPACK_MODE_MAX; i++) {
			if (unpack_pipelines[i].is_valid()) {
				rd->free_rid(unpack_pipelines[i]);
			}
		}
		if (unpack_shader_version.is_valid()) {
			unpack_shader.version_free(unpack_shader_version);
		}
		for (int i = 0; i < SCATTER_MODE_MAX; i++) {
			if (scatter_pipelines[i].is_valid()) {
				rd->free_rid(scatter_pipelines[i]);
			}
		}
		if (scatter_shader_version.is_valid()) {
			scatter_shader.version_free(scatter_shader_version);
		}
	}

	if (singleton == this) {
		singleton = nullptr;
	}
}

void GPUSceneStorage::_release_global_mega_pool() {
	_clear_vertex_array_cache();
	RD *rd = RD::get_singleton();
	if (rd != nullptr) {
		if (mega_index_array.is_valid()) {
			rd->free_rid(mega_index_array);
		}
		if (mega_index_buffer.is_valid()) {
			rd->free_rid(mega_index_buffer);
		}
		if (mega_pos_buffer.is_valid()) {
			rd->free_rid(mega_pos_buffer);
		}
		if (mega_norm_tan_buffer.is_valid()) {
			rd->free_rid(mega_norm_tan_buffer);
		}
		if (mega_color_buffer.is_valid()) {
			rd->free_rid(mega_color_buffer);
		}
		if (mega_uv_buffer.is_valid()) {
			rd->free_rid(mega_uv_buffer);
		}
		if (mega_uv2_buffer.is_valid()) {
			rd->free_rid(mega_uv2_buffer);
		}
	}
	mega_index_array = RID();
	mega_index_buffer = RID();
	mega_pos_buffer = RID();
	mega_norm_tan_buffer = RID();
	mega_color_buffer = RID();
	mega_uv_buffer = RID();
	mega_uv2_buffer = RID();
	mega_vertex_capacity = 0;
	mega_vertex_used = 0;
	mega_index_capacity = 0;
	mega_index_used = 0;
}

void GPUSceneStorage::_clear_vertex_array_cache() {
	RD *rd = RD::get_singleton();
	if (rd != nullptr) {
		for (const KeyValue<VertexArrayKey, CachedVertexArray> &kv : vertex_array_cache) {
			if (kv.value.vertex_array.is_valid()) {
				rd->free_rid(kv.value.vertex_array);
			}
		}
	}
	vertex_array_cache.clear();
}

void GPUSceneStorage::_resize_storage_buffer(RID &r_buffer, uint32_t &r_old_bytes, uint32_t p_new_bytes, bool p_indirect) {
	RD *rd = RD::get_singleton();
	BitField<RD::BufferCreationBits> creation_bits = RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT;
	if (!p_indirect) {
		creation_bits.set_flag(RD::BUFFER_CREATION_AS_STORAGE_BIT);
	}
	RID new_buf = p_indirect ? rd->storage_buffer_create(p_new_bytes, Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT)
							 : rd->storage_buffer_create(p_new_bytes, Vector<uint8_t>(), 0, creation_bits);
	if (r_buffer.is_valid()) {
		if (r_old_bytes > 0) {
			rd->buffer_copy(r_buffer, new_buf, 0, 0, MIN(r_old_bytes, p_new_bytes));
		}
		rd->free_rid(r_buffer);
	}
	r_buffer = new_buf;
	r_old_bytes = p_new_bytes;
}

void GPUSceneStorage::_ensure_global_resources() {
	if (resources_initialized || !supported) {
		return;
	}
	RD *rd = RD::get_singleton();
	resources_initialized = true;

	Vector<uint8_t> zero_bytes;
	zero_bytes.resize(16);
	memset(zero_bytes.ptrw(), 0, 16);
	default_zero_vb = rd->vertex_buffer_create(16, zero_bytes, RD::BUFFER_CREATION_AS_STORAGE_BIT);
	default_dummy_ssbo = rd->storage_buffer_create(16, zero_bytes);

	// Initial MegaPool capacities: 256K vertices (~10 MiB), 1M indices (4 MiB).
	_ensure_mega_vertex_capacity(262144);
	_ensure_mega_index_capacity(1048576);

	{
		Vector<String> unpack_modes;
		unpack_modes.push_back("\n#define MODE_UNPACK_VERTICES\n");
		unpack_modes.push_back("\n#define MODE_UNPACK_INDICES_16\n");
		unpack_modes.push_back("\n#define MODE_UNPACK_INDICES_32\n");
		unpack_modes.push_back("\n#define MODE_GENERATE_INDICES\n");
		unpack_shader.initialize(unpack_modes);
		unpack_shader_version = unpack_shader.version_create();
		for (int i = 0; i < UNPACK_MODE_MAX; i++) {
			unpack_pipelines[i] = rd->compute_pipeline_create(unpack_shader.version_get_shader(unpack_shader_version, i));
		}
	}

	{
		Vector<String> scatter_modes;
		scatter_modes.push_back("\n#define MODE_SCATTER_PATCHES\n");
		scatter_modes.push_back("\n#define MODE_COMMIT_PREV_XFORMS\n");
		scatter_shader.initialize(scatter_modes);
		scatter_shader_version = scatter_shader.version_create();
		for (int i = 0; i < SCATTER_MODE_MAX; i++) {
			scatter_pipelines[i] = rd->compute_pipeline_create(scatter_shader.version_get_shader(scatter_shader_version, i));
		}
	}
}

void GPUSceneStorage::_ensure_mega_vertex_capacity(uint32_t p_needed_vertices) {
	if (p_needed_vertices <= mega_vertex_capacity) {
		return;
	}
	RD *rd = RD::get_singleton();
	uint32_t new_cap = MAX(262144u, mega_vertex_capacity);
	while (new_cap < p_needed_vertices) {
		new_cap *= 2u;
	}

	auto grow_vb = [&](RID &r_buf, uint32_t p_stride) {
		uint32_t new_bytes = new_cap * p_stride;
		uint32_t old_bytes = mega_vertex_used * p_stride;
		RID new_buf = rd->vertex_buffer_create(new_bytes, Vector<uint8_t>(), RD::BUFFER_CREATION_AS_STORAGE_BIT);
		if (r_buf.is_valid()) {
			if (old_bytes > 0) {
				rd->buffer_copy(r_buf, new_buf, 0, 0, old_bytes);
			}
			rd->free_rid(r_buf);
		}
		r_buf = new_buf;
	};

	grow_vb(mega_pos_buffer, 12);
	grow_vb(mega_norm_tan_buffer, 8);
	grow_vb(mega_color_buffer, 4);
	grow_vb(mega_uv_buffer, 8);
	grow_vb(mega_uv2_buffer, 8);

	mega_vertex_capacity = new_cap;
	_clear_vertex_array_cache();
}

void GPUSceneStorage::_ensure_mega_index_capacity(uint32_t p_needed_indices) {
	if (p_needed_indices <= mega_index_capacity) {
		return;
	}
	RD *rd = RD::get_singleton();
	uint32_t new_cap = MAX(1048576u, mega_index_capacity);
	while (new_cap < p_needed_indices) {
		new_cap *= 2u;
	}

	if (mega_index_array.is_valid()) {
		rd->free_rid(mega_index_array);
		mega_index_array = RID();
	}

	uint32_t new_bytes = new_cap * sizeof(uint32_t);
	uint32_t old_bytes = mega_index_used * sizeof(uint32_t);
	RID new_buf = rd->index_buffer_create(new_cap, RD::INDEX_BUFFER_FORMAT_UINT32, Vector<uint8_t>(), false, RD::BUFFER_CREATION_AS_STORAGE_BIT);
	if (mega_index_buffer.is_valid()) {
		if (old_bytes > 0) {
			rd->buffer_copy(mega_index_buffer, new_buf, 0, 0, old_bytes);
		}
		rd->free_rid(mega_index_buffer);
	}
	mega_index_buffer = new_buf;
	mega_index_capacity = new_cap;
	mega_index_array = rd->index_array_create(mega_index_buffer, 0, mega_index_capacity);
}

void GPUSceneStorage::_ensure_scene_instance_capacity(GPUScene *p_scene, uint32_t p_needed_instances) {
	if (p_needed_instances <= p_scene->instance_capacity) {
		return;
	}
	RD *rd = RD::get_singleton();
	uint32_t old_cap = p_scene->instance_capacity;
	uint32_t new_cap = MAX(256u, old_cap);
	while (new_cap < p_needed_instances) {
		new_cap *= 2u;
	}
	uint32_t new_bytes = new_cap * sizeof(GPUSceneInstanceGPU);
	RID new_buf = rd->storage_buffer_create(new_bytes);
	if (p_scene->instances_buffer.is_valid()) {
		if (old_cap > 0) {
			rd->buffer_copy(p_scene->instances_buffer, new_buf, 0, 0, old_cap * sizeof(GPUSceneInstanceGPU));
		}
		rd->free_rid(p_scene->instances_buffer);
	}
	// Zero-init newly grown tail so uninitialized handles have ids.w == 0 (invisible).
	if (new_cap > old_cap) {
		uint32_t tail_offset = old_cap * sizeof(GPUSceneInstanceGPU);
		rd->buffer_clear(new_buf, tail_offset, new_bytes - tail_offset);
	}
	p_scene->instances_buffer = new_buf;
	p_scene->instance_capacity = new_cap;
}

static _FORCE_INLINE_ bool _flags_draw_main(uint32_t p_flags) {
	return (p_flags & GPUSceneStorage::INSTANCE_FLAG_VISIBLE) != 0u &&
			(p_flags & GPUSceneStorage::INSTANCE_FLAG_SHADOW_ONLY) == 0u;
}

static _FORCE_INLINE_ bool _flags_draw_shadow(uint32_t p_flags) {
	return (p_flags & (GPUSceneStorage::INSTANCE_FLAG_CAST_SHADOW | GPUSceneStorage::INSTANCE_FLAG_SHADOW_ONLY)) != 0u;
}

static _FORCE_INLINE_ AABB _sphere_to_aabb(const Vector3 &p_center, float p_radius) {
	float r = MAX(p_radius, 0.0f);
	Vector3 ext(r, r, r);
	return AABB(p_center - ext, ext * 2.0f);
}

void GPUSceneStorage::_track_instance(GPUScene *p_scene, uint32_t p_handle, int32_t p_new_bucket_id, uint32_t p_flags, const Vector3 &p_sphere_center, float p_sphere_radius) {
	if (p_handle >= p_scene->instance_tracks.size()) {
		p_scene->instance_tracks.resize(p_handle + 1u);
	}
	InstanceTrack &track = p_scene->instance_tracks[p_handle];

	const int32_t old_bucket_id = track.bucket_id;
	const bool old_valid = old_bucket_id >= 0 && uint32_t(old_bucket_id) < p_scene->buckets.size();
	const bool old_main = old_valid && _flags_draw_main(track.flags);
	const bool old_shadow = old_valid && _flags_draw_shadow(track.flags);

	const bool new_bucket_valid = p_new_bucket_id >= 0 && uint32_t(p_new_bucket_id) < p_scene->buckets.size() && p_scene->buckets[p_new_bucket_id].active;
	const int32_t eff_bucket = new_bucket_valid ? p_new_bucket_id : -1;
	const uint32_t eff_flags = (eff_bucket >= 0) ? p_flags : 0u;
	const bool new_main = eff_bucket >= 0 && _flags_draw_main(eff_flags);
	const bool new_shadow = eff_bucket >= 0 && _flags_draw_shadow(eff_flags);

	if (old_valid) {
		GPUSceneBucket &old_b = p_scene->buckets[old_bucket_id];
		if ((old_main || old_shadow) && old_b.instance_count_estimate > 0) {
			old_b.instance_count_estimate--;
		}
		if (old_main && old_b.visible_instance_count > 0) {
			old_b.visible_instance_count--;
		}
		if (old_shadow && old_b.shadow_instance_count > 0) {
			old_b.shadow_instance_count--;
		}
	}

	if (eff_bucket >= 0) {
		GPUSceneBucket &new_b = p_scene->buckets[eff_bucket];
		if (new_main || new_shadow) {
			new_b.instance_count_estimate++;
		}
		if (new_main) {
			new_b.visible_instance_count++;
		}
		if (new_shadow) {
			new_b.shadow_instance_count++;
		}
		if (old_bucket_id < 0 && !p_scene->bucket_bounds_dirty && p_sphere_radius > 0.0f) {
			AABB inst_aabb = _sphere_to_aabb(p_sphere_center, p_sphere_radius);
			if (new_main) {
				new_b.main_world_bounds = new_b.has_main_bounds ? new_b.main_world_bounds.merge(inst_aabb) : inst_aabb;
				new_b.has_main_bounds = true;
			}
			if (new_shadow) {
				new_b.shadow_world_bounds = new_b.has_shadow_bounds ? new_b.shadow_world_bounds.merge(inst_aabb) : inst_aabb;
				new_b.has_shadow_bounds = true;
			}
		} else {
			p_scene->bucket_bounds_dirty = true;
		}
	} else if (old_bucket_id >= 0) {
		p_scene->bucket_bounds_dirty = true;
	}

	track.bucket_id = eff_bucket;
	track.flags = eff_flags;
	track.sphere_center = p_sphere_center;
	track.sphere_radius = p_sphere_radius;
}

void GPUSceneStorage::ensure_bucket_bounds_fresh(GPUScene *p_scene) {
	if (p_scene == nullptr || !p_scene->bucket_bounds_dirty) {
		return;
	}
	for (GPUSceneBucket &bucket : p_scene->buckets) {
		bucket.has_main_bounds = false;
		bucket.has_shadow_bounds = false;
		bucket.main_world_bounds = AABB();
		bucket.shadow_world_bounds = AABB();
	}
	const uint32_t bucket_count = p_scene->buckets.size();
	for (const InstanceTrack &track : p_scene->instance_tracks) {
		if (track.bucket_id < 0 || uint32_t(track.bucket_id) >= bucket_count || track.sphere_radius <= 0.0f) {
			continue;
		}
		GPUSceneBucket &bucket = p_scene->buckets[track.bucket_id];
		if (!bucket.active) {
			continue;
		}
		AABB inst_aabb = _sphere_to_aabb(track.sphere_center, track.sphere_radius);
		if (_flags_draw_main(track.flags)) {
			bucket.main_world_bounds = bucket.has_main_bounds ? bucket.main_world_bounds.merge(inst_aabb) : inst_aabb;
			bucket.has_main_bounds = true;
		}
		if (_flags_draw_shadow(track.flags)) {
			bucket.shadow_world_bounds = bucket.has_shadow_bounds ? bucket.shadow_world_bounds.merge(inst_aabb) : inst_aabb;
			bucket.has_shadow_bounds = true;
		}
	}
	p_scene->bucket_bounds_dirty = false;
}

RID GPUSceneStorage::gpu_scene_allocate() {
	return scene_owner.allocate_rid();
}

void GPUSceneStorage::gpu_scene_initialize(RID p_scene) {
	_ensure_global_resources();
	scene_owner.initialize_rid(p_scene, GPUScene());
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	scene->initialized = true;
	active_scene_rids.push_back(p_scene);
}

bool GPUSceneStorage::free(RID p_rid) {
	if (!scene_owner.owns(p_rid)) {
		return false;
	}
	GPUScene *scene = scene_owner.get_or_null(p_rid);
	if (scene != nullptr) {
		for (GPUSceneBucket &bucket : scene->buckets) {
			if (bucket.active && bucket.bucket_rid.is_valid()) {
				bucket.uniforms.free(bucket.bucket_rid);
				bucket_rid_owner.free(bucket.bucket_rid);
			}
		}
		RD *rd = RD::get_singleton();
		if (rd != nullptr) {
			if (scene->surface_groups_buffer.is_valid()) {
				rd->free_rid(scene->surface_groups_buffer);
			}
			if (scene->chunks_buffer.is_valid()) {
				rd->free_rid(scene->chunks_buffer);
			}
			if (scene->instances_buffer.is_valid()) {
				rd->free_rid(scene->instances_buffer);
			}
			if (scene->patch_staging_buffer.is_valid()) {
				rd->free_rid(scene->patch_staging_buffer);
			}
			if (scene->commit_handles_buffer.is_valid()) {
				rd->free_rid(scene->commit_handles_buffer);
			}
		}
	}
	scene_owner.free(p_rid);
	active_scene_rids.erase(p_rid);
	if (active_scene_rids.is_empty()) {
		_release_global_mega_pool();
	}
	return true;
}

void GPUSceneStorage::gpu_scene_set_scenario(RID p_scene, RID p_scenario) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	scene->scenario = p_scenario;
}

void GPUSceneStorage::gpu_scene_set_enabled(RID p_scene, bool p_enabled) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	scene->enabled = p_enabled;
}

void GPUSceneStorage::gpu_scene_set_lod_bias(RID p_scene, float p_main_error_px, float p_shadow_error_px) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	scene->main_lod_error_px = MAX(0.0f, p_main_error_px);
	scene->shadow_lod_error_px = MAX(0.0f, p_shadow_error_px);
}

void GPUSceneStorage::gpu_scene_set_min_screen_radius(RID p_scene, float p_main_min_px, float p_shadow_min_px) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	scene->main_min_screen_radius_px = MAX(0.0f, p_main_min_px);
	scene->shadow_min_screen_radius_px = MAX(0.0f, p_shadow_min_px);
}

void GPUSceneStorage::gpu_scene_bind_mesh_surface(RID p_scene, int p_surface_group_id, RID p_mesh, int p_surface) {
	ERR_FAIL_COND(p_surface_group_id < 0);
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	if (!supported) {
		return;
	}
	_ensure_global_resources();

	if (uint32_t(p_surface_group_id) >= scene->surface_groups.size()) {
		uint32_t old_size = scene->surface_groups.size();
		scene->surface_groups.resize(p_surface_group_id + 1);
		scene->surface_groups_gpu.resize(p_surface_group_id + 1);
		for (uint32_t i = old_size; i < scene->surface_groups.size(); i++) {
			scene->surface_groups_gpu[i] = SurfaceGroupGPU{};
		}
	}

	SurfaceGroup &group = scene->surface_groups[p_surface_group_id];
	SurfaceGroupGPU &group_gpu = scene->surface_groups_gpu[p_surface_group_id];
	group.valid = false;
	group.source_mesh = p_mesh;
	group.source_surface = p_surface;
	group_gpu.valid = 0;
	scene->geometry_tables_dirty = true;

	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	ERR_FAIL_NULL(mesh_storage);
	int surf_count = mesh_storage->mesh_get_surface_count(p_mesh);
	ERR_FAIL_INDEX(p_surface, surf_count);
	ERR_FAIL_COND_MSG(mesh_storage->mesh_get_blend_shape_count(p_mesh) > 0, "GPUScene does not support blend shape meshes.");

	void *surf = mesh_storage->mesh_get_surface(p_mesh, uint32_t(p_surface));
	ERR_FAIL_NULL(surf);

	if (mesh_storage->mesh_surface_get_primitive(surf) != RSE::PRIMITIVE_TRIANGLES) {
		ERR_FAIL_MSG("GPUScene only supports PRIMITIVE_TRIANGLES surfaces.");
	}
	uint64_t format = mesh_storage->mesh_surface_get_format(surf);
	constexpr uint64_t forbidden = RSE::ARRAY_FLAG_USE_2D_VERTICES | RSE::ARRAY_FORMAT_BONES | RSE::ARRAY_FORMAT_WEIGHTS |
			RSE::ARRAY_FORMAT_CUSTOM0 | RSE::ARRAY_FORMAT_CUSTOM1 | RSE::ARRAY_FORMAT_CUSTOM2 | RSE::ARRAY_FORMAT_CUSTOM3;
	if ((format & forbidden) != 0) {
		ERR_FAIL_MSG("GPUScene surface has unsupported vertex format flags.");
	}

	uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(surf);
	ERR_FAIL_COND(vertex_count == 0);

	RID src_vb = mesh_storage->mesh_surface_get_vertex_buffer(surf);
	RID src_ab = mesh_storage->mesh_surface_get_attribute_buffer(surf);
	ERR_FAIL_COND(!src_vb.is_valid());

	uint32_t dst_vertex_offset = mega_vertex_used;
	_ensure_mega_vertex_capacity(dst_vertex_offset + vertex_count);
	mega_vertex_used += vertex_count;

	bool compressed = (format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) != 0;
	bool has_normal = (format & RSE::ARRAY_FORMAT_NORMAL) != 0;
	bool has_tangent = (format & RSE::ARRAY_FORMAT_TANGENT) != 0;
	bool has_color = (format & RSE::ARRAY_FORMAT_COLOR) != 0;
	bool has_uv = (format & RSE::ARRAY_FORMAT_TEX_UV) != 0;
	bool has_uv2 = (format & RSE::ARRAY_FORMAT_TEX_UV2) != 0;

	uint32_t unpack_flags = 0;
	if (compressed) {
		unpack_flags |= UNPACK_FLAG_COMPRESSED;
	}
	if (has_normal) {
		unpack_flags |= UNPACK_FLAG_HAS_NORMAL;
	}
	if (has_tangent) {
		unpack_flags |= UNPACK_FLAG_HAS_TANGENT;
	}
	if (has_color) {
		unpack_flags |= UNPACK_FLAG_HAS_COLOR;
	}
	if (has_uv) {
		unpack_flags |= UNPACK_FLAG_HAS_UV;
	}
	if (has_uv2) {
		unpack_flags |= UNPACK_FLAG_HAS_UV2;
	}

	uint32_t pos_stride_words = compressed ? 2u : 3u;
	uint32_t norm_offset_words = pos_stride_words * vertex_count;
	uint32_t norm_stride_words = (compressed || !has_tangent) ? 1u : 2u;

	uint32_t attrib_stride_words = 0;
	uint32_t color_word_ofs = 0xFFFFFFFFu;
	uint32_t uv_word_ofs = 0xFFFFFFFFu;
	uint32_t uv2_word_ofs = 0xFFFFFFFFu;
	if (has_color) {
		color_word_ofs = attrib_stride_words;
		attrib_stride_words += 1u;
	}
	if (has_uv) {
		uv_word_ofs = attrib_stride_words;
		attrib_stride_words += compressed ? 1u : 2u;
	}
	if (has_uv2) {
		uv2_word_ofs = attrib_stride_words;
		attrib_stride_words += compressed ? 1u : 2u;
	}

	AABB aabb = mesh_storage->mesh_surface_get_aabb(surf);
	Vector4 uv_scale = mesh_storage->mesh_surface_get_uv_scale(surf);

	UnpackPushConstant pc{};
	pc.aabb_pos_and_flags[0] = aabb.position.x;
	pc.aabb_pos_and_flags[1] = aabb.position.y;
	pc.aabb_pos_and_flags[2] = aabb.position.z;
	memcpy(&pc.aabb_pos_and_flags[3], &unpack_flags, sizeof(uint32_t));
	pc.aabb_size_and_pad[0] = aabb.size.x;
	pc.aabb_size_and_pad[1] = aabb.size.y;
	pc.aabb_size_and_pad[2] = aabb.size.z;
	pc.aabb_size_and_pad[3] = 0.0f;
	pc.uv_scale[0] = uv_scale.x;
	pc.uv_scale[1] = uv_scale.y;
	pc.uv_scale[2] = uv_scale.z;
	pc.uv_scale[3] = uv_scale.w;
	pc.pos_stride_words = pos_stride_words;
	pc.norm_offset_words = norm_offset_words;
	pc.norm_stride_words = norm_stride_words;
	pc.attrib_stride_words = attrib_stride_words;
	pc.color_word_ofs = color_word_ofs;
	pc.uv_word_ofs = uv_word_ofs;
	pc.uv2_word_ofs = uv2_word_ofs;
	pc.dst_vertex_offset = dst_vertex_offset;
	pc.count = vertex_count;
	pc.dst_first_index = 0;

	RD *rd = RD::get_singleton();
	UniformSetCacheRD *usc = UniformSetCacheRD::get_singleton();
	RID vert_shader = unpack_shader.version_get_shader(unpack_shader_version, UNPACK_MODE_VERTICES);

	RD::Uniform u_src0(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, src_vb);
	RD::Uniform u_src1(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, src_ab.is_valid() ? src_ab : default_dummy_ssbo);
	RID set_src = usc->get_cache(vert_shader, 0, u_src0, u_src1);

	RD::Uniform u_dst0(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, mega_pos_buffer);
	RD::Uniform u_dst1(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, mega_norm_tan_buffer);
	RD::Uniform u_dst2(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, mega_color_buffer);
	RD::Uniform u_dst3(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, mega_uv_buffer);
	RD::Uniform u_dst4(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, mega_uv2_buffer);
	RID set_dst = usc->get_cache(vert_shader, 1, u_dst0, u_dst1, u_dst2, u_dst3, u_dst4);

	{
		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, unpack_pipelines[UNPACK_MODE_VERTICES]);
		rd->compute_list_bind_uniform_set(cl, set_src, 0);
		rd->compute_list_bind_uniform_set(cl, set_dst, 1);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(pc));
		rd->compute_list_dispatch_threads(cl, vertex_count, 1, 1);
		rd->compute_list_end();
	}

	// Unpack LOD0 + LOD1..LODk index ranges.
	uint32_t base_index_count = mesh_storage->mesh_surface_get_index_count(surf, 0);
	bool is_indexed = base_index_count > 0;
	bool is_index_16 = vertex_count <= 65536 && vertex_count > 0;
	uint32_t lod_count = is_indexed ? mesh_storage->mesh_surface_get_lod_count(surf) : 0u;
	uint32_t total_chunks = 1u + lod_count;

	uint32_t first_chunk = scene->chunks_gpu.size();
	scene->chunks_gpu.resize(first_chunk + total_chunks);

	auto dispatch_index_unpack = [&](RID p_src_ib, uint32_t p_idx_count, uint32_t p_chunk_slot, float p_lod_error) {
		uint32_t dst_first_index = mega_index_used;
		_ensure_mega_index_capacity(dst_first_index + p_idx_count);
		mega_index_used += p_idx_count;

		UnpackMode idx_mode = !p_src_ib.is_valid()
				? UNPACK_MODE_GENERATE_INDICES
				: (is_index_16 ? UNPACK_MODE_INDICES_16 : UNPACK_MODE_INDICES_32);
		RID idx_shader = unpack_shader.version_get_shader(unpack_shader_version, idx_mode);

		pc.count = p_idx_count;
		pc.dst_first_index = dst_first_index;

		RID set_idx;
		RD::Uniform u_dst_ib(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, mega_index_buffer);
		if (idx_mode == UNPACK_MODE_GENERATE_INDICES) {
			set_idx = usc->get_cache(idx_shader, 0, u_dst_ib);
		} else {
			RD::Uniform u_src_ib(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, p_src_ib);
			set_idx = usc->get_cache(idx_shader, 0, u_src_ib, u_dst_ib);
		}

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, unpack_pipelines[idx_mode]);
		rd->compute_list_bind_uniform_set(cl, set_idx, 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(pc));
		rd->compute_list_dispatch_threads(cl, p_idx_count, 1, 1);
		rd->compute_list_end();

		StaticGeometryChunkGPU &chunk = scene->chunks_gpu[p_chunk_slot];
		chunk.first_index = dst_first_index;
		chunk.index_count = p_idx_count;
		chunk.vertex_offset = dst_vertex_offset;
		chunk.lod_error = p_lod_error;
	};

	if (!is_indexed) {
		dispatch_index_unpack(RID(), vertex_count, first_chunk, 0.0f);
	} else {
		RID lod0_ib = mesh_storage->mesh_surface_get_index_buffer(surf, 0);
		dispatch_index_unpack(lod0_ib, base_index_count, first_chunk, 0.0f);
		for (uint32_t l = 0; l < lod_count; l++) {
			uint32_t lod_idx_count = mesh_storage->mesh_surface_get_index_count(surf, l + 1);
			RID lod_ib = mesh_storage->mesh_surface_get_index_buffer(surf, l + 1);
			float edge_len = mesh_storage->mesh_surface_get_lod_edge_length(surf, l + 1);
			dispatch_index_unpack(lod_ib, lod_idx_count, first_chunk + 1 + l, edge_len);
		}
	}

	group.valid = true;
	group.first_chunk = first_chunk;
	group.chunk_count = total_chunks;
	group.local_aabb = aabb;

	Vector3 half_ext = aabb.size * 0.5f;
	Vector3 center = aabb.position + half_ext;
	float radius = half_ext.length();
	group_gpu.first_chunk = first_chunk;
	group_gpu.chunk_count = total_chunks;
	group_gpu.valid = 1u;
	group_gpu.local_center[0] = center.x;
	group_gpu.local_center[1] = center.y;
	group_gpu.local_center[2] = center.z;
	group_gpu.local_center[3] = radius;
	group_gpu.local_extent[0] = half_ext.x;
	group_gpu.local_extent[1] = half_ext.y;
	group_gpu.local_extent[2] = half_ext.z;
	group_gpu.local_extent[3] = 0.0f;
	scene->geometry_tables_dirty = true;
}

void GPUSceneStorage::gpu_scene_create_bucket(RID p_scene, int p_bucket_id, RID p_material, bool p_mirrored, uint32_t p_layers, int p_cast_shadow, bool p_non_uniform_scale) {
	ERR_FAIL_COND(p_bucket_id < 0);
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);

	if (uint32_t(p_bucket_id) >= scene->buckets.size()) {
		scene->buckets.resize(p_bucket_id + 1);
	}
	GPUSceneBucket &bucket = scene->buckets[p_bucket_id];
	if (bucket.active && bucket.bucket_rid.is_valid()) {
		bucket.uniforms.free(bucket.bucket_rid);
		bucket_rid_owner.free(bucket.bucket_rid);
		for (InstanceTrack &track : scene->instance_tracks) {
			if (track.bucket_id == p_bucket_id) {
				track.bucket_id = -1;
				track.flags = 0;
			}
		}
	}
	bucket = GPUSceneBucket{};
	bucket.active = true;
	bucket.bucket_rid = bucket_rid_owner.make_rid(GPUSceneBucketTag{});
	bucket.material = p_material;
	bucket.mirrored = p_mirrored;
	bucket.layers = p_layers;
	bucket.cast_shadow = static_cast<RSE::ShadowCastingSetting>(p_cast_shadow);
	bucket.uses_non_uniform_scale = p_non_uniform_scale;
	scene->bucket_bounds_dirty = true;

	bucket.uniforms.materials_start();
	if (p_material.is_valid()) {
		bucket.uniforms.materials_append(p_material);
	}
	bucket.uniforms.materials_finish(bucket.bucket_rid);
}

void GPUSceneStorage::gpu_scene_destroy_bucket(RID p_scene, int p_bucket_id) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	ERR_FAIL_INDEX(p_bucket_id, (int)scene->buckets.size());

	GPUSceneBucket &bucket = scene->buckets[p_bucket_id];
	if (bucket.active && bucket.bucket_rid.is_valid()) {
		bucket.uniforms.free(bucket.bucket_rid);
		bucket_rid_owner.free(bucket.bucket_rid);
	}
	bucket = GPUSceneBucket{};
	for (InstanceTrack &track : scene->instance_tracks) {
		if (track.bucket_id == p_bucket_id) {
			track.bucket_id = -1;
			track.flags = 0;
		}
	}
	scene->bucket_bounds_dirty = true;
}

void GPUSceneStorage::gpu_scene_set_bucket_material(RID p_scene, int p_bucket_id, RID p_material) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	ERR_FAIL_INDEX(p_bucket_id, (int)scene->buckets.size());

	GPUSceneBucket &bucket = scene->buckets[p_bucket_id];
	ERR_FAIL_COND(!bucket.active);
	if (bucket.material == p_material) {
		return;
	}
	bucket.material = p_material;
	bucket.uniforms.materials_start();
	if (p_material.is_valid()) {
		bucket.uniforms.materials_append(p_material);
	}
	bucket.uniforms.materials_finish(bucket.bucket_rid);
}

void GPUSceneStorage::gpu_scene_set_bucket_shader_parameter(RID p_scene, int p_bucket_id, const StringName &p_param, const Variant &p_value) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	ERR_FAIL_INDEX(p_bucket_id, (int)scene->buckets.size());

	GPUSceneBucket &bucket = scene->buckets[p_bucket_id];
	ERR_FAIL_COND(!bucket.active || !bucket.bucket_rid.is_valid());
	bucket.uniforms.set(bucket.bucket_rid, p_param, p_value);
}

void GPUSceneStorage::gpu_scene_update_instances_packed(RID p_scene, const PackedByteArray &p_packed_patches) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	if (p_packed_patches.is_empty()) {
		return;
	}
	ERR_FAIL_COND_MSG((p_packed_patches.size() % sizeof(GPUSceneInstancePatch)) != 0, "Packed patch size must be a multiple of 128 bytes.");

	uint32_t count = uint32_t(p_packed_patches.size() / sizeof(GPUSceneInstancePatch));
	const GPUSceneInstancePatch *src = reinterpret_cast<const GPUSceneInstancePatch *>(p_packed_patches.ptr());
	uint32_t dst_ofs = scene->pending_patches.size();
	scene->pending_patches.resize(dst_ofs + count);
	memcpy(scene->pending_patches.ptr() + dst_ofs, src, p_packed_patches.size());

	for (uint32_t i = 0; i < count; i++) {
		uint32_t h = src[i].meta[0];
		uint32_t bucket_id = src[i].meta[2];
		uint32_t flags = src[i].state[0];
		if (h + 1u > scene->active_instance_hwm) {
			scene->active_instance_hwm = h + 1u;
		}
		bool draws = (flags & (INSTANCE_FLAG_VISIBLE | INSTANCE_FLAG_CAST_SHADOW | INSTANCE_FLAG_SHADOW_ONLY)) != 0;
		Vector3 center(src[i].world_sphere[0], src[i].world_sphere[1], src[i].world_sphere[2]);
		float radius = src[i].world_sphere[3];
		_track_instance(scene, h, draws ? int32_t(bucket_id) : -1, flags, center, radius);
	}
}

void GPUSceneStorage::gpu_scene_free_instances(RID p_scene, const PackedInt32Array &p_handles) {
	GPUScene *scene = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(scene);
	if (p_handles.is_empty()) {
		return;
	}
	uint32_t count = uint32_t(p_handles.size());
	uint32_t dst_ofs = scene->pending_patches.size();
	scene->pending_patches.resize(dst_ofs + count);
	GPUSceneInstancePatch zero_patch{};
	zero_patch.state[1] = 1u; // reset_prev = 1
	for (uint32_t i = 0; i < count; i++) {
		int32_t h = p_handles[i];
		ERR_CONTINUE(h < 0);
		GPUSceneInstancePatch patch = zero_patch;
		patch.meta[0] = uint32_t(h);
		scene->pending_patches[dst_ofs + i] = patch;
		if (uint32_t(h) + 1u > scene->active_instance_hwm) {
			scene->active_instance_hwm = uint32_t(h) + 1u;
		}
		_track_instance(scene, uint32_t(h), -1, 0u, Vector3(), 0.0f);
	}
}

void GPUSceneStorage::_flush_scene_geometry_tables(GPUScene *p_scene) {
	if (!p_scene->geometry_tables_dirty) {
		return;
	}
	p_scene->geometry_tables_dirty = false;
	RD *rd = RD::get_singleton();

	if (!p_scene->surface_groups_gpu.is_empty()) {
		uint32_t bytes = p_scene->surface_groups_gpu.size() * sizeof(SurfaceGroupGPU);
		if (bytes > p_scene->surface_groups_capacity) {
			if (p_scene->surface_groups_buffer.is_valid()) {
				rd->free_rid(p_scene->surface_groups_buffer);
			}
			uint32_t cap = MAX(64u * uint32_t(sizeof(SurfaceGroupGPU)), bytes * 2u);
			p_scene->surface_groups_buffer = rd->storage_buffer_create(cap);
			p_scene->surface_groups_capacity = cap;
		}
		rd->buffer_update(p_scene->surface_groups_buffer, 0, bytes, p_scene->surface_groups_gpu.ptr());
	}

	if (!p_scene->chunks_gpu.is_empty()) {
		uint32_t bytes = p_scene->chunks_gpu.size() * sizeof(StaticGeometryChunkGPU);
		if (bytes > p_scene->chunks_capacity) {
			if (p_scene->chunks_buffer.is_valid()) {
				rd->free_rid(p_scene->chunks_buffer);
			}
			uint32_t cap = MAX(256u * uint32_t(sizeof(StaticGeometryChunkGPU)), bytes * 2u);
			p_scene->chunks_buffer = rd->storage_buffer_create(cap);
			p_scene->chunks_capacity = cap;
		}
		rd->buffer_update(p_scene->chunks_buffer, 0, bytes, p_scene->chunks_gpu.ptr());
	}
}

void GPUSceneStorage::flush_pending_updates() {
	if (!supported || !resources_initialized) {
		return;
	}
	RD *rd = RD::get_singleton();
	UniformSetCacheRD *usc = UniformSetCacheRD::get_singleton();

	for (const RID &scene_rid : active_scene_rids) {
		GPUScene *scene = scene_owner.get_or_null(scene_rid);
		if (scene == nullptr) {
			continue;
		}
		_flush_scene_geometry_tables(scene);

		if (scene->active_instance_hwm > scene->instance_capacity) {
			_ensure_scene_instance_capacity(scene, scene->active_instance_hwm);
		}
		if (!scene->instances_buffer.is_valid()) {
			continue;
		}

		// Step 1: commit previous frame's moved handles so stationary frames have zero motion vectors.
		if (!scene->prev_moved_handles.is_empty()) {
			uint32_t commit_count = scene->prev_moved_handles.size();
			uint32_t commit_bytes = commit_count * sizeof(uint32_t);
			if (commit_bytes > scene->commit_handles_capacity) {
				if (scene->commit_handles_buffer.is_valid()) {
					rd->free_rid(scene->commit_handles_buffer);
				}
				uint32_t cap = MAX(256u * uint32_t(sizeof(uint32_t)), commit_bytes * 2u);
				scene->commit_handles_buffer = rd->storage_buffer_create(cap);
				scene->commit_handles_capacity = cap;
			}
			rd->buffer_update(scene->commit_handles_buffer, 0, commit_bytes, scene->prev_moved_handles.ptr());

			RID sh = scatter_shader.version_get_shader(scatter_shader_version, SCATTER_MODE_COMMIT_PREV);
			RD::Uniform u0(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, scene->commit_handles_buffer);
			RD::Uniform u1(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, scene->instances_buffer);
			RID set0 = usc->get_cache(sh, 0, u0, u1);
			ScatterPushConstant pc{ commit_count, 0, 0, 0 };

			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, scatter_pipelines[SCATTER_MODE_COMMIT_PREV]);
			rd->compute_list_bind_uniform_set(cl, set0, 0);
			rd->compute_list_set_push_constant(cl, &pc, sizeof(pc));
			rd->compute_list_dispatch_threads(cl, commit_count, 1, 1);
			rd->compute_list_end();

			scene->prev_moved_handles.clear();
		}

		// Step 2: scatter this frame's dirty instance patches.
		if (!scene->pending_patches.is_empty()) {
			if (scene->pending_patches.size() > 1u) {
				HashMap<uint32_t, uint32_t> handle_to_slot;
				handle_to_slot.reserve(scene->pending_patches.size());
				uint32_t compacted = 0;
				for (uint32_t i = 0; i < scene->pending_patches.size(); i++) {
					const GPUSceneInstancePatch &patch = scene->pending_patches[i];
					uint32_t h = patch.meta[0];
					if (uint32_t *existing = handle_to_slot.getptr(h)) {
						uint32_t merged_reset = scene->pending_patches[*existing].state[1] | patch.state[1];
						scene->pending_patches[*existing] = patch;
						scene->pending_patches[*existing].state[1] = merged_reset;
					} else {
						handle_to_slot[h] = compacted;
						if (compacted != i) {
							scene->pending_patches[compacted] = patch;
						}
						compacted++;
					}
				}
				scene->pending_patches.resize(compacted);
			}

			uint32_t patch_count = scene->pending_patches.size();
			uint32_t patch_bytes = patch_count * sizeof(GPUSceneInstancePatch);
			if (patch_bytes > scene->patch_staging_capacity) {
				if (scene->patch_staging_buffer.is_valid()) {
					rd->free_rid(scene->patch_staging_buffer);
				}
				uint32_t cap = MAX(256u * uint32_t(sizeof(GPUSceneInstancePatch)), patch_bytes * 2u);
				scene->patch_staging_buffer = rd->storage_buffer_create(cap);
				scene->patch_staging_capacity = cap;
			}
			rd->buffer_update(scene->patch_staging_buffer, 0, patch_bytes, scene->pending_patches.ptr());

			RID sh = scatter_shader.version_get_shader(scatter_shader_version, SCATTER_MODE_PATCHES);
			RD::Uniform u0(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, scene->patch_staging_buffer);
			RD::Uniform u1(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, scene->instances_buffer);
			RID set0 = usc->get_cache(sh, 0, u0, u1);
			ScatterPushConstant pc{ patch_count, 0, 0, 0 };

			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, scatter_pipelines[SCATTER_MODE_PATCHES]);
			rd->compute_list_bind_uniform_set(cl, set0, 0);
			rd->compute_list_set_push_constant(cl, &pc, sizeof(pc));
			rd->compute_list_dispatch_threads(cl, patch_count, 1, 1);
			rd->compute_list_end();

			scene->prev_moved_handles.resize(patch_count);
			for (uint32_t i = 0; i < patch_count; i++) {
				scene->prev_moved_handles[i] = scene->pending_patches[i].meta[0];
			}
			scene->pending_patches.clear();
		}
	}
}

void GPUSceneStorage::get_scenes_for_scenario(RID p_scenario, LocalVector<GPUScene *> &r_scenes) {
	r_scenes.clear();
	if (!supported || !p_scenario.is_valid()) {
		return;
	}
	for (const RID &scene_rid : active_scene_rids) {
		GPUScene *scene = scene_owner.get_or_null(scene_rid);
		if (scene != nullptr && scene->enabled && scene->scenario == p_scenario && scene->active_instance_hwm > 0) {
			r_scenes.push_back(scene);
		}
	}
}

void GPUSceneStorage::get_vertex_array_and_format(uint64_t p_input_mask, bool p_input_motion_vectors, RID &r_vertex_array, RD::VertexFormatID &r_vertex_format) {
	_ensure_global_resources();
	VertexArrayKey key{ p_input_mask, p_input_motion_vectors };
	if (const CachedVertexArray *cached = vertex_array_cache.getptr(key)) {
		r_vertex_array = cached->vertex_array;
		r_vertex_format = cached->vertex_format;
		return;
	}

	Vector<RD::VertexAttribute> attributes;
	Vector<RID> buffers;
	Vector<uint64_t> offsets;

	for (int i = 0; i < RSE::ARRAY_INDEX; i++) {
		if (!(p_input_mask & (1ULL << i))) {
			continue;
		}
		RD::VertexAttribute vd;
		vd.location = i;
		vd.offset = 0;
		RID buf = default_zero_vb;

		switch (i) {
			case RSE::ARRAY_VERTEX: {
				vd.format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
				vd.stride = 12;
				buf = mega_pos_buffer;
			} break;
			case RSE::ARRAY_NORMAL: {
				vd.format = RD::DATA_FORMAT_R16G16B16A16_UNORM;
				vd.stride = 8;
				buf = mega_norm_tan_buffer;
			} break;
			case RSE::ARRAY_TANGENT: {
				vd.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
				vd.stride = 0;
				buf = default_zero_vb;
			} break;
			case RSE::ARRAY_COLOR: {
				vd.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
				vd.stride = 4;
				buf = mega_color_buffer;
			} break;
			case RSE::ARRAY_TEX_UV: {
				vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
				vd.stride = 8;
				buf = mega_uv_buffer;
			} break;
			case RSE::ARRAY_TEX_UV2: {
				vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
				vd.stride = 8;
				buf = mega_uv2_buffer;
			} break;
			case RSE::ARRAY_BONES: {
				vd.format = RD::DATA_FORMAT_R32G32B32A32_UINT;
				vd.stride = 0;
			} break;
			default: {
				vd.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
				vd.stride = 0;
			} break;
		}

		attributes.push_back(vd);
		buffers.push_back(buf);
		offsets.push_back(0);

		if (p_input_motion_vectors && (i == RSE::ARRAY_VERTEX || i == RSE::ARRAY_NORMAL || i == RSE::ARRAY_TANGENT)) {
			RD::VertexAttribute prev_vd = vd;
			if (i == RSE::ARRAY_VERTEX) {
				prev_vd.location = 12; // MeshStorage::ATTRIBUTE_LOCATION_PREV_VERTEX
			} else if (i == RSE::ARRAY_NORMAL) {
				prev_vd.location = 13; // MeshStorage::ATTRIBUTE_LOCATION_PREV_NORMAL
			} else {
				prev_vd.location = 14; // MeshStorage::ATTRIBUTE_LOCATION_PREV_TANGENT
			}
			attributes.push_back(prev_vd);
			buffers.push_back(buf);
			offsets.push_back(0);
		}
	}

	const bool has_prev_tangent = p_input_motion_vectors && (p_input_mask & (1ULL << RSE::ARRAY_TANGENT));
	if (!has_prev_tangent && (p_input_mask & (1ULL << 14))) {
		RD::VertexAttribute vd;
		vd.location = 14;
		vd.offset = 0;
		vd.format = RD::DATA_FORMAT_R32G32B32A32_UINT;
		vd.stride = 0;
		attributes.push_back(vd);
		buffers.push_back(default_zero_vb);
		offsets.push_back(0);
	}
	if (p_input_mask & (1ULL << 15)) {
		RD::VertexAttribute vd;
		vd.location = 15;
		vd.offset = 0;
		vd.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
		vd.stride = 0;
		attributes.push_back(vd);
		buffers.push_back(default_zero_vb);
		offsets.push_back(0);
	}

	RD *rd = RD::get_singleton();
	CachedVertexArray entry;
	entry.vertex_format = rd->vertex_format_create(attributes);
	entry.vertex_array = rd->vertex_array_create(mega_vertex_capacity, entry.vertex_format, buffers, offsets);
	vertex_array_cache[key] = entry;

	r_vertex_array = entry.vertex_array;
	r_vertex_format = entry.vertex_format;
}

} // namespace RendererRD
