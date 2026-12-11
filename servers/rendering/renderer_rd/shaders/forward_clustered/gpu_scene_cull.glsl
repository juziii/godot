#[compute]
#version 450

#VERSION_DEFINES

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

#define INSTANCE_FLAG_VISIBLE (1u << 0)
#define INSTANCE_FLAG_CAST_SHADOW (1u << 1)
#define INSTANCE_FLAG_SHADOW_ONLY (1u << 2)

#define BUCKET_FLAG_ACTIVE (1u << 0)
#define BUCKET_FLAG_DRAW_MAIN (1u << 1)
#define BUCKET_FLAG_DRAW_SHADOW (1u << 2)

struct GPUSceneInstanceGPU {
	vec4 xform_row0;
	vec4 xform_row1;
	vec4 xform_row2;
	vec4 prev_row0;
	vec4 prev_row1;
	vec4 prev_row2;
	vec4 color;
	vec4 custom;
	vec4 world_sphere;
	uvec4 ids; // x = surface_group_id, y = bucket_id, z = layer_mask, w = flags
};

struct SurfaceGroupGPU {
	uint first_chunk;
	uint chunk_count;
	uint valid;
	uint pad0;
	vec4 local_center; // xyz = local OBB center, w = local bounding sphere radius
	vec4 local_extent; // xyz = local OBB half-extents, w = 0
};

struct StaticGeometryChunkGPU {
	uint first_index;
	uint index_count;
	uint vertex_offset;
	float lod_error;
};

struct BucketMetaGPU {
	uint cmd_base;
	uint cmd_capacity;
	uint bucket_layers;
	uint bucket_flags;
};

struct DrawIndexedIndirectCmd {
	uint index_count;
	uint instance_count;
	uint first_index;
	int vertex_offset;
	uint first_instance;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Instances {
	GPUSceneInstanceGPU instances[];
};

layout(set = 0, binding = 1, std430) restrict readonly buffer SurfaceGroups {
	SurfaceGroupGPU surface_groups[];
};

layout(set = 0, binding = 2, std430) restrict readonly buffer Chunks {
	StaticGeometryChunkGPU chunks[];
};

layout(set = 0, binding = 3, std430) restrict readonly buffer BucketMeta {
	BucketMetaGPU bucket_meta[];
};

layout(set = 1, binding = 0, std430) restrict writeonly buffer VisibleTransforms {
	vec4 visible_transforms[];
};

layout(set = 1, binding = 1, std430) restrict writeonly buffer IndirectCmds {
	DrawIndexedIndirectCmd indirect_cmds[];
};

layout(set = 1, binding = 2, std430) restrict buffer BucketDrawCounts {
	uint bucket_draw_counts[];
};

layout(set = 1, binding = 3, std430) restrict buffer VisCounter {
	uint vis_counter[];
};

layout(set = 2, binding = 0, std140) uniform CullViewUBO {
	vec4 frustum_planes[6];
	vec4 cam_pos_and_lod_mult;
	vec4 lod_params;   // x = lod_threshold, y = lod_is_ortho, z = is_shadow, w = dp_max_range
	vec4 cull_cam_pos; // xyz = cull camera origin, w = 0
	vec4 cull_params;  // x = min_screen_radius_ratio, y = view_is_ortho, z = view_proj_width_mult, w = ortho_min_world_radius
	uvec4 counts;      // x = instance_hwm, y = surface_group_count, z = bucket_count, w = visible_layers_mask
	uvec4 limits;      // x = max_visible_instances, y = prev_slot_offset, z = reserved0, w = reserved1
}
view;

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= view.counts.x) {
		return;
	}

	GPUSceneInstanceGPU inst = instances[i];
	uint flags = inst.ids.w;
	bool is_shadow = view.lod_params.z > 0.5;

	if (is_shadow) {
		if ((flags & (INSTANCE_FLAG_CAST_SHADOW | INSTANCE_FLAG_SHADOW_ONLY)) == 0u) {
			return;
		}
	} else {
		if ((flags & INSTANCE_FLAG_VISIBLE) == 0u || (flags & INSTANCE_FLAG_SHADOW_ONLY) != 0u) {
			return;
		}
	}

	uint sg_id = inst.ids.x;
	uint bucket_id = inst.ids.y;
	if (sg_id >= view.counts.y || bucket_id >= view.counts.z) {
		return;
	}

	SurfaceGroupGPU sg = surface_groups[sg_id];
	if (sg.valid == 0u || sg.chunk_count == 0u) {
		return;
	}

	BucketMetaGPU bm = bucket_meta[bucket_id];
	if ((bm.bucket_flags & BUCKET_FLAG_ACTIVE) == 0u || bm.cmd_capacity == 0u) {
		return;
	}
	if (is_shadow) {
		if ((bm.bucket_flags & BUCKET_FLAG_DRAW_SHADOW) == 0u) {
			return;
		}
	} else {
		if ((bm.bucket_flags & BUCKET_FLAG_DRAW_MAIN) == 0u) {
			return;
		}
	}

	if (((inst.ids.z & bm.bucket_layers) & view.counts.w) == 0u) {
		return;
	}

	vec4 sphere = inst.world_sphere;
	if (sphere.w <= 0.0) {
		return;
	}

	vec3 c0 = vec3(inst.xform_row0.x, inst.xform_row1.x, inst.xform_row2.x);
	vec3 c1 = vec3(inst.xform_row0.y, inst.xform_row1.y, inst.xform_row2.y);
	vec3 c2 = vec3(inst.xform_row0.z, inst.xform_row1.z, inst.xform_row2.z);
	vec3 t = vec3(inst.xform_row0.w, inst.xform_row1.w, inst.xform_row2.w);

	vec3 obb_center = c0 * sg.local_center.x + c1 * sg.local_center.y + c2 * sg.local_center.z + t;
	vec3 obb_ext = sg.local_extent.xyz;
	for (int p = 0; p < 6; p++) {
		vec4 pl = view.frustum_planes[p];
		float r = abs(dot(pl.xyz, c0)) * obb_ext.x + abs(dot(pl.xyz, c1)) * obb_ext.y + abs(dot(pl.xyz, c2)) * obb_ext.z;
		if (dot(pl.xyz, obb_center) - pl.w > r) {
			return;
		}
	}

	if (view.lod_params.w > 0.0) {
		if (length(sphere.xyz - view.cam_pos_and_lod_mult.xyz) - sphere.w > view.lod_params.w) {
			return;
		}
	}

	if (view.cull_params.x > 0.0) {
		if (view.cull_params.y > 0.5) {
			if (sphere.w < view.cull_params.w) {
				return;
			}
		} else {
			float dist_center = length(obb_center - view.cull_cam_pos.xyz);
			if (dist_center > sphere.w) {
				float proj_radius_ratio = sphere.w / max(dist_center * view.cull_params.z, 1e-5);
				if (proj_radius_ratio < view.cull_params.x) {
					return;
				}
			}
		}
	}

	float model_scale = max(length(c0), max(length(c1), length(c2)));

	float lod_dist = (view.lod_params.y > 0.5) ? 1.0 : max(length(sphere.xyz - view.cam_pos_and_lod_mult.xyz) - sphere.w, 1e-4);
	float dist_thresh = max(lod_dist * view.cam_pos_and_lod_mult.w, 1e-5);

	uint chosen_chunk = sg.first_chunk;
	if (view.lod_params.x > 0.0 && sg.chunk_count > 1u) {
		for (uint c = 1u; c < sg.chunk_count; c++) {
			StaticGeometryChunkGPU ch = chunks[sg.first_chunk + c];
			float screen_size = ch.lod_error * model_scale / dist_thresh;
			if (screen_size > view.lod_params.x) {
				break;
			}
			chosen_chunk = sg.first_chunk + c;
		}
	}

	StaticGeometryChunkGPU ch = chunks[chosen_chunk];
	if (ch.index_count == 0u) {
		return;
	}

	uint vis_slot = atomicAdd(vis_counter[0], 1u);
	if (vis_slot >= view.limits.x) {
		return;
	}

	uint dst_ofs = vis_slot * 5u;
	visible_transforms[dst_ofs + 0u] = inst.xform_row0;
	visible_transforms[dst_ofs + 1u] = inst.xform_row1;
	visible_transforms[dst_ofs + 2u] = inst.xform_row2;
	visible_transforms[dst_ofs + 3u] = inst.color;
	visible_transforms[dst_ofs + 4u] = inst.custom;

	if (view.limits.y > 0u) {
		uint prev_ofs = (view.limits.y + vis_slot) * 5u;
		visible_transforms[prev_ofs + 0u] = inst.prev_row0;
		visible_transforms[prev_ofs + 1u] = inst.prev_row1;
		visible_transforms[prev_ofs + 2u] = inst.prev_row2;
		visible_transforms[prev_ofs + 3u] = inst.color;
		visible_transforms[prev_ofs + 4u] = inst.custom;
	}

	uint local_draw = atomicAdd(bucket_draw_counts[bucket_id], 1u);
	if (local_draw >= bm.cmd_capacity) {
		return;
	}

	indirect_cmds[bm.cmd_base + local_draw] = DrawIndexedIndirectCmd(
			ch.index_count,
			1u,
			ch.first_index,
			int(ch.vertex_offset),
			vis_slot);
}
