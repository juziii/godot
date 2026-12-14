#[compute]

#version 460

#VERSION_DEFINES

#if !defined(MODE_CLEAR_CELLS) && !defined(MODE_CLEAR_SPLIT_SH)
#extension GL_EXT_ray_query : require
#endif

#include "voxel_rt_gi_common_inc.glsl"

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

#ifdef MODE_CLEAR_CELLS

layout(set = 0, binding = 1, std430) restrict readonly buffer ClearWorkBuffer {
	uint clear_items[];
};

layout(rgba8, set = 0, binding = 2) uniform restrict writeonly image3D sky_vis_l0;
layout(rgba8, set = 0, binding = 3) uniform restrict writeonly image3D sky_vis_l1;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image3D sh_r_l0;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image3D sh_g_l0;
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image3D sh_b_l0;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image3D sh_r_l1;
layout(rgba16f, set = 0, binding = 8) uniform restrict writeonly image3D sh_g_l1;
layout(rgba16f, set = 0, binding = 9) uniform restrict writeonly image3D sh_b_l1;

layout(push_constant, std430) uniform ClearPush {
	uint clear_count;
	uint pad0;
	uint pad1;
	uint pad2;
} push;

void main() {
	uint idx = gl_GlobalInvocationID.x;
	if (idx >= push.clear_count) {
		return;
	}
	uint c = clear_items[idx];
	ivec3 tc = ivec3(int(c & 0x3FFu), int((c >> 10u) & 0x3FFu), int((c >> 20u) & 0x3FFu));
	uint level = (c >> 30u) & 1u;
	if (level == 0u) {
		imageStore(sky_vis_l0, tc, vec4(0.0));
		imageStore(sh_r_l0, tc, vec4(0.0));
		imageStore(sh_g_l0, tc, vec4(0.0));
		imageStore(sh_b_l0, tc, vec4(0.0));
	} else {
		imageStore(sky_vis_l1, tc, vec4(0.0));
		imageStore(sh_r_l1, tc, vec4(0.0));
		imageStore(sh_g_l1, tc, vec4(0.0));
		imageStore(sh_b_l1, tc, vec4(0.0));
	}
}

#elif defined(MODE_CLEAR_SPLIT_SH)

layout(set = 0, binding = 1, std430) restrict buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

layout(push_constant, std430) uniform ClearSplitPush {
	uint split_count;
	uint pad0;
	uint pad1;
	uint pad2;
} push;

void main() {
	uint idx = gl_GlobalInvocationID.x;
	if (idx >= push.split_count || idx >= fp.split_pool_capacity) {
		return;
	}
	split_pool[idx].sh_r = vec4(0.0);
	split_pool[idx].sh_g = vec4(0.0);
	split_pool[idx].sh_b = vec4(0.0);
}

#else

layout(set = 0, binding = 1) uniform accelerationStructureEXT tlas;

layout(set = 0, binding = 2, std430) restrict readonly buffer InstanceMetaBuffer {
	FVoxelRtGiInstanceMeta instance_metas[];
};

layout(set = 0, binding = 3, std430) restrict readonly buffer PrimitiveBuffer {
	FVoxelRtGiPrimitive primitives[];
};

layout(set = 0, binding = 4, std430) restrict readonly buffer EmissivePaletteBuffer {
	vec4 emissive_palette[];
};

// Each entry: .x = packed_coord (x[0..9] | y[10..19] | z[20..29] | level[30] | sub_part[31]), .y = split_slot
layout(set = 0, binding = 5, std430) restrict readonly buffer SkyVisWorkBuffer {
	uvec2 work_items[];
};

layout(r16ui, set = 0, binding = 6) uniform restrict readonly uimage3D edge_mask_l0;
layout(r16ui, set = 0, binding = 7) uniform restrict readonly uimage3D edge_mask_l1;

layout(rgba8, set = 0, binding = 8) uniform restrict writeonly image3D sky_vis_l0;
layout(rgba8, set = 0, binding = 9) uniform restrict writeonly image3D sky_vis_l1;

layout(set = 0, binding = 10, std430) restrict buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

#include "voxel_rt_gi_trace_inc.glsl"

vec3 vgi_cell_sample_center(ivec3 cell, uint level, uint sub_part, uint edge_mask) {
	vec3 anchor = level == 0u ? fp.anchor_l0_m : fp.anchor_l1_m;
	float cell_size = level == 0u ? fp.cell_size_l0_m : fp.cell_size_l1_m;
	vec3 local_offset = vec3(0.5);
	uint mode = (edge_mask & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
	if (mode == VGI_SPLIT_DIAG_UP) {
		local_offset = sub_part == 0u ? vec3(0.28, 0.5, 0.72) : vec3(0.72, 0.5, 0.28);
	} else if (mode == VGI_SPLIT_DIAG_DOWN) {
		local_offset = sub_part == 0u ? vec3(0.28, 0.5, 0.28) : vec3(0.72, 0.5, 0.72);
	}
	return anchor + (vec3(cell) + local_offset) * cell_size;
}

void main() {
	uint idx = gl_GlobalInvocationID.x;
	if (idx >= fp.skyvis_count) {
		return;
	}

	uvec2 item = work_items[idx];
	uint p = item.x;
	ivec3 cell = ivec3(int(p & 0x3FFu), int((p >> 10u) & 0x3FFu), int((p >> 20u) & 0x3FFu));
	uint level = (p >> 30u) & 1u;
	uint sub_part = (p >> 31u) & 1u;

	ivec3 tc = vgi_logical_to_texel(cell, fp, level);
	uint mask = level == 0u ? imageLoad(edge_mask_l0, tc).r : imageLoad(edge_mask_l1, tc).r;
	if ((mask & VGI_CELL_SOLID) != 0u) {
		if (sub_part == 0u) {
			if (level == 0u) imageStore(sky_vis_l0, tc, vec4(0.0));
			else imageStore(sky_vis_l1, tc, vec4(0.0));
		}
		return;
	}

	vec3 origin = vgi_cell_sample_center(cell, level, sub_part, mask);
	bool has_tlas = (floatBitsToUint(fp.camera_world_pos_and_flags.w) & (1u << 3)) != 0u;

	float vis_sum = 0.0;
	vec3 dir_sum = vec3(0.0);
	const uint ray_count = 16u;
	float jitter = float(vgi_hash_u32(p ^ fp.frame_counter) & 0xFFFFu) / 65536.0;

	if (has_tlas) {
		for (uint r = 0u; r < ray_count; r++) {
			vec3 dir = vgi_uniform_hemisphere(r, ray_count, jitter);
			// Trace long enough to clear roof/overhangs up to 64 m.
			if (vgi_trace_shadow(origin, dir, 0.02, 64.0)) {
				vis_sum += 1.0;
				dir_sum += dir;
			}
		}
	} else {
		vis_sum = float(ray_count);
		dir_sum = vec3(0.0, 1.0, 0.0);
	}

	float vis = vis_sum / float(ray_count);
	vec3 avg_dir = length(dir_sum) > 1e-4 ? normalize(dir_sum) : vec3(0.0, 1.0, 0.0);
	vec4 sky_val = vec4(vis, avg_dir * 0.5 + 0.5);

	if (sub_part == 1u && item.y < fp.split_pool_capacity) {
		split_pool[item.y].sky_vis = sky_val;
	} else if (level == 0u) {
		imageStore(sky_vis_l0, tc, sky_val);
	} else {
		imageStore(sky_vis_l1, tc, sky_val);
	}
}

#endif
