/**************************************************************************/
/*  gpu_scene_culler.cpp                                            */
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

#include "gpu_scene_culler.h"

#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererSceneRenderImplementation {

enum {
	BUCKET_FLAG_ACTIVE = 1u << 0,
	BUCKET_FLAG_DRAW_MAIN = 1u << 1,
	BUCKET_FLAG_DRAW_SHADOW = 1u << 2,
};

static _FORCE_INLINE_ bool _aabb_intersects_frustum(const AABB &p_aabb, const Vector<Plane> &p_planes, bool p_skip_near) {
	const Vector3 min_p = p_aabb.position;
	const Vector3 max_p = p_aabb.position + p_aabb.size;
	const int start_p = p_skip_near ? 1 : 0;
	for (int p = start_p; p < p_planes.size(); p++) {
		const Plane &pl = p_planes[p];
		// Outward-facing frustum planes match gpu_scene_cull.glsl: distance_to(n_vertex) > 0 is outside.
		Vector3 n_vertex(
				pl.normal.x >= 0.0f ? min_p.x : max_p.x,
				pl.normal.y >= 0.0f ? min_p.y : max_p.y,
				pl.normal.z >= 0.0f ? min_p.z : max_p.z);
		if (pl.distance_to(n_vertex) > 0.0f) {
			return false;
		}
	}
	return true;
}

static _FORCE_INLINE_ bool _aabb_intersects_sphere(const AABB &p_aabb, const Vector3 &p_center, float p_radius) {
	if (p_radius <= 0.0f) {
		return true;
	}
	const Vector3 min_p = p_aabb.position;
	const Vector3 max_p = p_aabb.position + p_aabb.size;
	Vector3 closest = p_center.clamp(min_p, max_p);
	return closest.distance_squared_to(p_center) <= p_radius * p_radius;
}

GPUSceneCuller::~GPUSceneCuller() {
	cleanup();
}

void GPUSceneCuller::initialize(RID p_transforms_shader) {
	if (initialized) {
		return;
	}
	RD *rd = RD::get_singleton();
	RendererRD::GPUSceneStorage *storage = RendererRD::GPUSceneStorage::get_singleton();
	if (rd == nullptr || storage == nullptr || !storage->is_supported() || p_transforms_shader.is_null()) {
		return;
	}

	transforms_shader = p_transforms_shader;

	Vector<String> modes;
	modes.push_back("\n");
	cull_shader.initialize(modes);
	cull_shader_version = cull_shader.version_create();
	cull_pipeline = rd->compute_pipeline_create(cull_shader.version_get_shader(cull_shader_version, 0));
	initialized = true;
}

void GPUSceneCuller::cleanup() {
	RD *rd = RD::get_singleton();
	if (rd != nullptr) {
		for (ViewBuffers *vb : view_pool) {
			if (vb == nullptr) {
				continue;
			}
			if (vb->cull_ubo.is_valid()) {
				rd->free_rid(vb->cull_ubo);
			}
			if (vb->bucket_meta_buffer.is_valid()) {
				rd->free_rid(vb->bucket_meta_buffer);
			}
			if (vb->visible_transforms_buffer.is_valid()) {
				rd->free_rid(vb->visible_transforms_buffer);
			}
			if (vb->indirect_cmds_buffer.is_valid()) {
				rd->free_rid(vb->indirect_cmds_buffer);
			}
			if (vb->bucket_draw_counts_buffer.is_valid()) {
				rd->free_rid(vb->bucket_draw_counts_buffer);
			}
			if (vb->vis_counter_buffer.is_valid()) {
				rd->free_rid(vb->vis_counter_buffer);
			}
			memdelete(vb);
		}
	} else {
		for (ViewBuffers *vb : view_pool) {
			memdelete(vb);
		}
	}
	view_pool.clear();

	if (initialized && rd != nullptr) {
		if (cull_pipeline.is_valid()) {
			rd->free_rid(cull_pipeline);
		}
		if (cull_shader_version.is_valid()) {
			cull_shader.version_free(cull_shader_version);
		}
	}
	cull_pipeline = RID();
	cull_shader_version = RID();
	transforms_shader = RID();
	initialized = false;
	pool_cursor = 0;
}

void GPUSceneCuller::begin_frame(uint64_t p_frame_number) {
	if (last_frame_number != p_frame_number) {
		last_frame_number = p_frame_number;
		pool_cursor = 0;
	}
}

GPUSceneCuller::ViewBuffers *GPUSceneCuller::_acquire_view_buffers(uint32_t p_bucket_count, uint32_t p_total_cmd_capacity, uint32_t p_transforms_vec4_count) {
	RD *rd = RD::get_singleton();
	if (pool_cursor >= view_pool.size()) {
		ViewBuffers *vb = memnew(ViewBuffers);
		vb->cull_ubo = rd->uniform_buffer_create(sizeof(CullViewUBO));
		vb->vis_counter_buffer = rd->storage_buffer_create(sizeof(uint32_t) * 4u);
		view_pool.push_back(vb);
	}
	ViewBuffers *vb = view_pool[pool_cursor++];

	if (p_bucket_count > vb->bucket_meta_capacity) {
		if (vb->bucket_meta_buffer.is_valid()) {
			rd->free_rid(vb->bucket_meta_buffer);
		}
		uint32_t new_cap = Math::nearest_power_of_2_templated(MAX(64u, p_bucket_count));
		vb->bucket_meta_buffer = rd->storage_buffer_create(new_cap * sizeof(BucketMetaGPU));
		vb->bucket_meta_capacity = new_cap;
	}

	if (p_bucket_count > vb->bucket_draw_counts_capacity) {
		if (vb->bucket_draw_counts_buffer.is_valid()) {
			rd->free_rid(vb->bucket_draw_counts_buffer);
		}
		uint32_t new_cap = Math::nearest_power_of_2_templated(MAX(64u, p_bucket_count));
		vb->bucket_draw_counts_buffer = rd->storage_buffer_create(new_cap * sizeof(uint32_t), Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		vb->bucket_draw_counts_capacity = new_cap;
	}

	if (p_total_cmd_capacity > vb->indirect_cmds_capacity) {
		if (vb->indirect_cmds_buffer.is_valid()) {
			rd->free_rid(vb->indirect_cmds_buffer);
		}
		uint32_t new_cap = Math::nearest_power_of_2_templated(MAX(256u, p_total_cmd_capacity));
		vb->indirect_cmds_buffer = rd->storage_buffer_create(new_cap * sizeof(uint32_t) * 5u, Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		vb->indirect_cmds_capacity = new_cap;
	}

	if (p_transforms_vec4_count > vb->visible_transforms_vec4_capacity) {
		if (vb->visible_transforms_buffer.is_valid()) {
			rd->free_rid(vb->visible_transforms_buffer);
		}
		uint32_t new_cap = Math::nearest_power_of_2_templated(MAX(2048u, p_transforms_vec4_count));
		vb->visible_transforms_buffer = rd->storage_buffer_create(new_cap * sizeof(float) * 4u);
		vb->visible_transforms_vec4_capacity = new_cap;
	}

	return vb;
}

void GPUSceneCuller::cull_scenes(RID p_scenario, const ViewCullParams &p_params, LocalVector<CullViewResult> &r_results) {
	r_results.clear();
	if (!initialized || !p_scenario.is_valid()) {
		return;
	}

	RendererRD::GPUSceneStorage *storage = RendererRD::GPUSceneStorage::get_singleton();
	if (storage == nullptr || !storage->is_supported()) {
		return;
	}

	thread_local LocalVector<RendererRD::GPUSceneStorage::GPUScene *> scenes;
	storage->get_scenes_for_scenario(p_scenario, scenes);
	if (scenes.is_empty()) {
		return;
	}

	RD *rd = RD::get_singleton();
	UniformSetCacheRD *usc = UniformSetCacheRD::get_singleton();
	RID shader_rd = cull_shader.version_get_shader(cull_shader_version, 0);

	Vector<Plane> frustum_planes;
	if (!p_params.use_dp) {
		frustum_planes = p_params.cam_projection.get_projection_planes(p_params.cam_transform);
	}

	thread_local LocalVector<BucketMetaGPU> bucket_meta_cpu;

	for (RendererRD::GPUSceneStorage::GPUScene *scene : scenes) {
		if (scene == nullptr || scene->active_instance_hwm == 0 || !scene->instances_buffer.is_valid() ||
				!scene->surface_groups_buffer.is_valid() || !scene->chunks_buffer.is_valid()) {
			continue;
		}
		uint32_t bucket_count = scene->buckets.size();
		if (bucket_count == 0) {
			continue;
		}

		storage->ensure_bucket_bounds_fresh(scene);

		bucket_meta_cpu.resize(bucket_count);
		uint32_t cmd_cursor = 0;

		CullViewResult result;
		result.scene = scene;

		for (uint32_t b = 0; b < bucket_count; b++) {
			const RendererRD::GPUSceneStorage::GPUSceneBucket &bucket = scene->buckets[b];
			BucketMetaGPU bm{};
			const uint32_t pass_count = p_params.is_shadow ? bucket.shadow_instance_count : bucket.visible_instance_count;
			if (bucket.active && pass_count > 0 && (bucket.layers & p_params.visible_layers) != 0) {
				bool draw_main = bucket.cast_shadow != RSE::SHADOW_CASTING_SETTING_SHADOWS_ONLY;
				bool draw_shadow = bucket.cast_shadow != RSE::SHADOW_CASTING_SETTING_OFF;
				bool eligible_for_pass = p_params.is_shadow ? draw_shadow : draw_main;
				if (eligible_for_pass) {
					bool in_view = true;
					bool has_bounds = p_params.is_shadow ? bucket.has_shadow_bounds : bucket.has_main_bounds;
					if (has_bounds) {
						const AABB &bounds = p_params.is_shadow ? bucket.shadow_world_bounds : bucket.main_world_bounds;
						if (p_params.use_dp) {
							in_view = _aabb_intersects_sphere(bounds, p_params.cam_transform.origin, p_params.dp_max_range);
						} else if (!frustum_planes.is_empty()) {
							in_view = _aabb_intersects_frustum(bounds, frustum_planes, p_params.use_pancake);
						}
					}
					if (in_view) {
						bm.cmd_base = cmd_cursor;
						bm.cmd_capacity = pass_count;
						bm.bucket_layers = bucket.layers;
						bm.bucket_flags = BUCKET_FLAG_ACTIVE | (draw_main ? BUCKET_FLAG_DRAW_MAIN : 0u) | (draw_shadow ? BUCKET_FLAG_DRAW_SHADOW : 0u);

						CulledBucketDraw draw;
						draw.bucket_index = b;
						draw.cmd_offset_bytes = cmd_cursor * uint32_t(sizeof(uint32_t) * 5u);
						draw.count_offset_bytes = b * uint32_t(sizeof(uint32_t));
						draw.max_draw_count = pass_count;
						result.buckets.push_back(draw);

						cmd_cursor += pass_count;
					}
				}
			}
			bucket_meta_cpu[b] = bm;
		}

		if (cmd_cursor == 0 || result.buckets.is_empty()) {
			continue;
		}

		uint32_t max_visible = cmd_cursor;
		uint32_t prev_slot_offset = p_params.write_motion_vectors ? max_visible : 0u;
		uint32_t transforms_vec4_count = (p_params.write_motion_vectors ? 2u : 1u) * max_visible * 5u;

		ViewBuffers *vb = _acquire_view_buffers(bucket_count, cmd_cursor, transforms_vec4_count);

		CullViewUBO ubo{};
		for (int p = 0; p < 6; p++) {
			if (p_params.use_dp || p >= frustum_planes.size() || (p == 0 && p_params.use_pancake)) {
				ubo.frustum_planes[p][0] = 0.0f;
				ubo.frustum_planes[p][1] = 0.0f;
				ubo.frustum_planes[p][2] = 0.0f;
				ubo.frustum_planes[p][3] = 1e30f;
			} else {
				const Plane &pl = frustum_planes[p];
				ubo.frustum_planes[p][0] = pl.normal.x;
				ubo.frustum_planes[p][1] = pl.normal.y;
				ubo.frustum_planes[p][2] = pl.normal.z;
				ubo.frustum_planes[p][3] = pl.d;
			}
		}

		float effective_threshold = p_params.screen_mesh_lod_threshold;
		if (effective_threshold > 0.0f) {
			float target_px = p_params.is_shadow ? scene->shadow_lod_error_px : scene->main_lod_error_px;
			if (target_px > 0.0f && p_params.viewport_width > 0) {
				effective_threshold = target_px / float(p_params.viewport_width);
			}
		}

		ubo.cam_pos_and_lod_mult[0] = p_params.lod_cam_position.x;
		ubo.cam_pos_and_lod_mult[1] = p_params.lod_cam_position.y;
		ubo.cam_pos_and_lod_mult[2] = p_params.lod_cam_position.z;
		ubo.cam_pos_and_lod_mult[3] = p_params.lod_distance_multiplier;

		ubo.lod_params[0] = effective_threshold;
		ubo.lod_params[1] = (!p_params.is_shadow && p_params.is_orthogonal) ? 1.0f : 0.0f;
		ubo.lod_params[2] = p_params.is_shadow ? 1.0f : 0.0f;
		ubo.lod_params[3] = p_params.use_dp ? p_params.dp_max_range : 0.0f;

		float min_screen_px = p_params.is_shadow ? scene->shadow_min_screen_radius_px : scene->main_min_screen_radius_px;
		if (p_params.use_dp) {
			min_screen_px = 0.0f;
		}
		float view_proj_width_mult = MAX(Math::abs(p_params.cam_projection.get_lod_multiplier()), 1e-5f);
		float min_screen_ratio = (min_screen_px > 0.0f && p_params.cull_viewport_width > 0) ? (min_screen_px / float(p_params.cull_viewport_width)) : 0.0f;
		float ortho_min_world_radius = p_params.is_orthogonal ? (min_screen_ratio * view_proj_width_mult) : 0.0f;

		ubo.cull_cam_pos[0] = p_params.cam_transform.origin.x;
		ubo.cull_cam_pos[1] = p_params.cam_transform.origin.y;
		ubo.cull_cam_pos[2] = p_params.cam_transform.origin.z;
		ubo.cull_cam_pos[3] = 0.0f;

		ubo.cull_params[0] = min_screen_ratio;
		ubo.cull_params[1] = p_params.is_orthogonal ? 1.0f : 0.0f;
		ubo.cull_params[2] = view_proj_width_mult;
		ubo.cull_params[3] = ortho_min_world_radius;

		ubo.counts[0] = scene->active_instance_hwm;
		ubo.counts[1] = scene->surface_groups_gpu.size();
		ubo.counts[2] = bucket_count;
		ubo.counts[3] = p_params.visible_layers;

		ubo.limits[0] = max_visible;
		ubo.limits[1] = prev_slot_offset;
		ubo.limits[2] = 0;
		ubo.limits[3] = 0;

		rd->buffer_update(vb->cull_ubo, 0, sizeof(CullViewUBO), &ubo);
		rd->buffer_update(vb->bucket_meta_buffer, 0, bucket_count * sizeof(BucketMetaGPU), bucket_meta_cpu.ptr());
		rd->buffer_clear(vb->bucket_draw_counts_buffer, 0, bucket_count * sizeof(uint32_t));
		rd->buffer_clear(vb->vis_counter_buffer, 0, sizeof(uint32_t) * 4u);

		RD::Uniform u00(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, scene->instances_buffer);
		RD::Uniform u01(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, scene->surface_groups_buffer);
		RD::Uniform u02(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, scene->chunks_buffer);
		RD::Uniform u03(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, vb->bucket_meta_buffer);
		RID set0 = usc->get_cache(shader_rd, 0, u00, u01, u02, u03);

		RD::Uniform u10(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, vb->visible_transforms_buffer);
		RD::Uniform u11(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, vb->indirect_cmds_buffer);
		RD::Uniform u12(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, vb->bucket_draw_counts_buffer);
		RD::Uniform u13(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, vb->vis_counter_buffer);
		RID set1 = usc->get_cache(shader_rd, 1, u10, u11, u12, u13);

		RD::Uniform u20(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, vb->cull_ubo);
		RID set2 = usc->get_cache(shader_rd, 2, u20);

		{
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, cull_pipeline);
			rd->compute_list_bind_uniform_set(cl, set0, 0);
			rd->compute_list_bind_uniform_set(cl, set1, 1);
			rd->compute_list_bind_uniform_set(cl, set2, 2);
			rd->compute_list_dispatch_threads(cl, scene->active_instance_hwm, 1, 1);
			rd->compute_list_end();
		}

		RD::Uniform u_xform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, vb->visible_transforms_buffer);
		result.transforms_uniform_set = usc->get_cache(transforms_shader, 2, u_xform);
		result.prev_slot_offset = prev_slot_offset;
		result.indirect_cmds_buffer = vb->indirect_cmds_buffer;
		result.bucket_draw_counts_buffer = vb->bucket_draw_counts_buffer;

		r_results.push_back(result);
	}
}

} // namespace RendererSceneRenderImplementation
