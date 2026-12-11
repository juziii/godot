/**************************************************************************/
/*  gpu_scene_culler.h                                              */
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

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/gpu_scene_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/gpu_scene_storage.h"
#include "servers/rendering/rendering_device.h"

namespace RendererSceneRenderImplementation {

class GPUSceneCuller {
public:
	struct ViewCullParams {
		Projection cam_projection;
		Transform3D cam_transform;
		Vector3 lod_cam_position;
		float lod_distance_multiplier = 1.0f;
		float screen_mesh_lod_threshold = 0.0f;
		int32_t viewport_width = 1;
		int32_t cull_viewport_width = 1;
		uint32_t visible_layers = 0xFFFFFFFFu;
		bool is_orthogonal = false;
		bool is_shadow = false;
		bool use_pancake = false;
		bool use_dp = false;
		float dp_max_range = 0.0f;
		bool write_motion_vectors = false;
	};

	struct CulledBucketDraw {
		uint32_t bucket_index = 0;
		uint32_t cmd_offset_bytes = 0;
		uint32_t count_offset_bytes = 0;
		uint32_t max_draw_count = 0;
		uint32_t instance_data_index = 0;
	};

	struct CullViewResult {
		RendererRD::GPUSceneStorage::GPUScene *scene = nullptr;
		RID transforms_uniform_set;
		uint32_t prev_slot_offset = 0;
		RID indirect_cmds_buffer;
		RID bucket_draw_counts_buffer;
		LocalVector<CulledBucketDraw> buckets;
	};

private:
	struct BucketMetaGPU {
		uint32_t cmd_base;
		uint32_t cmd_capacity;
		uint32_t bucket_layers;
		uint32_t bucket_flags;
	};
	static_assert(sizeof(BucketMetaGPU) == 16);

	struct CullViewUBO {
		float frustum_planes[6][4];
		float cam_pos_and_lod_mult[4];
		float lod_params[4];  // x = lod_threshold, y = lod_is_ortho, z = is_shadow, w = dp_max_range
		float cull_cam_pos[4]; // xyz = cull camera origin, w = 0
		float cull_params[4];  // x = min_screen_radius_ratio, y = view_is_ortho, z = view_proj_width_mult, w = ortho_min_world_radius
		uint32_t counts[4];
		uint32_t limits[4];
	};
	static_assert(sizeof(CullViewUBO) == 192);

	struct ViewBuffers {
		RID cull_ubo;
		RID bucket_meta_buffer;
		uint32_t bucket_meta_capacity = 0; // element count
		RID visible_transforms_buffer;
		uint32_t visible_transforms_vec4_capacity = 0; // vec4 count
		RID indirect_cmds_buffer;
		uint32_t indirect_cmds_capacity = 0; // command count
		RID bucket_draw_counts_buffer;
		uint32_t bucket_draw_counts_capacity = 0; // uint count
		RID vis_counter_buffer;
	};

	bool initialized = false;
	RID transforms_shader;
	GpuSceneCullShaderRD cull_shader;
	RID cull_shader_version;
	RID cull_pipeline;

	LocalVector<ViewBuffers *> view_pool;
	uint32_t pool_cursor = 0;
	uint64_t last_frame_number = UINT64_MAX;

	ViewBuffers *_acquire_view_buffers(uint32_t p_bucket_count, uint32_t p_total_cmd_capacity, uint32_t p_transforms_vec4_count);

public:
	~GPUSceneCuller();

	void initialize(RID p_transforms_shader);
	void cleanup();

	void begin_frame(uint64_t p_frame_number);
	void cull_scenes(RID p_scenario, const ViewCullParams &p_params, LocalVector<CullViewResult> &r_results);
};

} // namespace RendererSceneRenderImplementation
