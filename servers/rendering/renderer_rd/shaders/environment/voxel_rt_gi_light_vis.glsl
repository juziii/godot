#[compute]

#version 460

#VERSION_DEFINES

#include "voxel_rt_gi_common_inc.glsl"

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

layout(set = 0, binding = 1) uniform utexture3D light_occ_l0;
layout(set = 0, binding = 2) uniform sampler nearest_clamp;

layout(set = 0, binding = 3, std430) restrict readonly buffer LocalLightBuffer {
	FVoxelRtGiLight local_lights[];
};

layout(set = 0, binding = 4, std430) restrict readonly buffer LightVisMetaBuffer {
	FVoxelRtGiLightVisMeta light_vis_meta[];
};

layout(set = 0, binding = 5, std430) restrict writeonly buffer LightVisBitsBuffer {
	uint light_vis_bits[];
};

layout(push_constant, std430) uniform LightVisPush {
	uint meta_idx;
	uint light_idx;
	uint word_count;
	uint pad0;
} push;

uint vgi_fetch_occ_mask(ivec3 world_cell, ivec3 anchor_cell, ivec3 dims) {
	ivec3 lc = world_cell - anchor_cell;
	if (any(lessThan(lc, ivec3(0))) || any(greaterThanEqual(lc, dims))) {
		return 0u;
	}
	ivec3 tc = vgi_world_to_texel(world_cell, dims);
	return texelFetch(usampler3D(light_occ_l0, nearest_clamp), tc, 0).r;
}

bool vgi_diag_crossed(vec3 p_enter, vec3 p_exit, uint mask) {
	if ((mask & VGI_DIAG_BLOCKED) == 0u) {
		return false;
	}
	uint mode = (mask & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
	if (mode == VGI_SPLIT_DIAG_UP) {
		float d0 = p_enter.z - p_enter.x;
		float d1 = p_exit.z - p_exit.x;
		return (d0 > 1e-4 && d1 < -1e-4) || (d0 < -1e-4 && d1 > 1e-4);
	}
	if (mode == VGI_SPLIT_DIAG_DOWN) {
		float d0 = (p_enter.x + p_enter.z) - 1.0;
		float d1 = (p_exit.x + p_exit.z) - 1.0;
		return (d0 > 1e-4 && d1 < -1e-4) || (d0 < -1e-4 && d1 > 1e-4);
	}
	return false;
}

bool vgi_trace_grid_ray(vec3 g0, ivec3 c0, vec3 g1, ivec3 c1, ivec3 anchor_cell, ivec3 dims) {
	ivec3 lc0 = c0 - anchor_cell;
	if (any(lessThan(lc0, ivec3(0))) || any(greaterThanEqual(lc0, dims))) {
		return true;
	}
	uint cur_mask = vgi_fetch_occ_mask(c0, anchor_cell, dims);
	if ((cur_mask & VGI_CELL_VALID) == 0u) {
		return true;
	}
	if (c0 == c1) {
		return !vgi_diag_crossed(g0 - vec3(c0), g1 - vec3(c0), cur_mask);
	}

	vec3 delta = g1 - g0;
	ivec3 step_dir = ivec3(
		delta.x > 1e-6 ? 1 : (delta.x < -1e-6 ? -1 : 0),
		delta.y > 1e-6 ? 1 : (delta.y < -1e-6 ? -1 : 0),
		delta.z > 1e-6 ? 1 : (delta.z < -1e-6 ? -1 : 0)
	);
	vec3 inv_delta = vec3(
		step_dir.x != 0 ? 1.0 / abs(delta.x) : 1e30,
		step_dir.y != 0 ? 1.0 / abs(delta.y) : 1e30,
		step_dir.z != 0 ? 1.0 / abs(delta.z) : 1e30
	);
	vec3 t_max = vec3(
		step_dir.x > 0 ? (float(c0.x + 1) - g0.x) * inv_delta.x : (step_dir.x < 0 ? (g0.x - float(c0.x)) * inv_delta.x : 1e30),
		step_dir.y > 0 ? (float(c0.y + 1) - g0.y) * inv_delta.y : (step_dir.y < 0 ? (g0.y - float(c0.y)) * inv_delta.y : 1e30),
		step_dir.z > 0 ? (float(c0.z + 1) - g0.z) * inv_delta.z : (step_dir.z < 0 ? (g0.z - float(c0.z)) * inv_delta.z : 1e30)
	);

	ivec3 c = c0;
	float t_enter = 0.0;

	for (int iter = 0; iter < 64; iter++) {
		float t_next = min(t_max.x, min(t_max.y, t_max.z));
		float t_exit = min(1.0, t_next);
		vec3 p_enter = (g0 + delta * t_enter) - vec3(c);
		vec3 p_exit = (g0 + delta * t_exit) - vec3(c);

		if (vgi_diag_crossed(p_enter, p_exit, cur_mask)) {
			return false;
		}
		if (c == c1 || t_next > 1.0) {
			return true;
		}

		ivec3 axis_step = ivec3(0);
		if (t_max.x <= t_max.y && t_max.x <= t_max.z) {
			axis_step.x = step_dir.x;
			t_max.x += inv_delta.x;
		} else if (t_max.y <= t_max.z) {
			axis_step.y = step_dir.y;
			t_max.y += inv_delta.y;
		} else {
			axis_step.z = step_dir.z;
			t_max.z += inv_delta.z;
		}

		ivec3 next_c = c + axis_step;
		ivec3 next_lc = next_c - anchor_cell;
		if (any(lessThan(next_lc, ivec3(0))) || any(greaterThanEqual(next_lc, dims))) {
			return true;
		}
		uint next_mask = vgi_fetch_occ_mask(next_c, anchor_cell, dims);
		if ((next_mask & VGI_CELL_VALID) == 0u) {
			return true;
		}
		if (vgi_step_axis_blocked(cur_mask, next_mask, axis_step)) {
			return false;
		}
		if ((next_mask & VGI_CELL_SOLID) != 0u) {
			return false;
		}

		c = next_c;
		cur_mask = next_mask;
		t_enter = t_exit;
	}
	return true;
}

vec3 vgi_split_centroid(uint split_mode, uint sub_part) {
	if (split_mode == VGI_SPLIT_DIAG_UP) {
		return sub_part == 0u ? vec3(0.28, 0.5, 0.72) : vec3(0.72, 0.5, 0.28);
	}
	return sub_part == 0u ? vec3(0.28, 0.5, 0.28) : vec3(0.72, 0.5, 0.72);
}

void main() {
	uint local_word = gl_GlobalInvocationID.x;
	if (local_word >= push.word_count) {
		return;
	}

	FVoxelRtGiLightVisMeta meta = light_vis_meta[push.meta_idx];
	if ((meta.flags & 1u) == 0u || meta.word_offset == 0xFFFFFFFFu) {
		return;
	}

	uint total_cells = uint(meta.box_dims.x * meta.box_dims.y * meta.box_dims.z);
	if (push.light_idx >= fp.light_count) {
		light_vis_bits[meta.word_offset + local_word] = 0xFFFFFFFFu;
		return;
	}

	FVoxelRtGiLight light = local_lights[push.light_idx];
	float cs = max(fp.cell_size_l0_m, 0.01);
	ivec3 anchor_cell = vgi_anchor_cell(fp, 0u);
	ivec3 dims = fp.dims_l0;

	vec3 g_light = light.position_m / cs;
	ivec3 light_cell = ivec3(floor(g_light));
	uint light_mask = vgi_fetch_occ_mask(light_cell, anchor_cell, dims);

	if ((light_mask & VGI_CELL_VALID) != 0u && (light_mask & VGI_CELL_SOLID) != 0u) {
		bool recovered = false;
		if ((light.flags & 1u) != 0u && dot(light.direction, light.direction) > 1e-6) {
			ivec3 fwd_c = ivec3(floor(g_light + normalize(light.direction) * 0.5));
			uint fm = vgi_fetch_occ_mask(fwd_c, anchor_cell, dims);
			if ((fm & VGI_CELL_VALID) != 0u && (fm & VGI_CELL_SOLID) == 0u) {
				light_cell = fwd_c;
				light_mask = fm;
				g_light = vec3(light_cell) + vec3(0.5);
				recovered = true;
			}
		}
		if (!recovered) {
			const ivec3 probe_dirs[6] = ivec3[6](
				ivec3(0, 1, 0), ivec3(1, 0, 0), ivec3(-1, 0, 0),
				ivec3(0, 0, 1), ivec3(0, 0, -1), ivec3(0, -1, 0)
			);
			for (int a = 0; a < 6; a++) {
				ivec3 nc = light_cell + probe_dirs[a];
				uint nm = vgi_fetch_occ_mask(nc, anchor_cell, dims);
				if ((nm & VGI_CELL_VALID) != 0u && (nm & VGI_CELL_SOLID) == 0u) {
					light_cell = nc;
					light_mask = nm;
					g_light = vec3(light_cell) + vec3(0.5);
					break;
				}
			}
		}
	}

	vec3 light_local = clamp(g_light - vec3(light_cell), vec3(0.02), vec3(0.98));
	if ((light_mask & VGI_EDGE_NEG_X) != 0u) light_local.x = max(light_local.x, 0.08);
	if ((light_mask & VGI_EDGE_POS_X) != 0u) light_local.x = min(light_local.x, 0.92);
	if ((light_mask & VGI_EDGE_NEG_Y) != 0u) light_local.y = max(light_local.y, 0.08);
	if ((light_mask & VGI_EDGE_POS_Y) != 0u) light_local.y = min(light_local.y, 0.92);
	if ((light_mask & VGI_EDGE_NEG_Z) != 0u) light_local.z = max(light_local.z, 0.08);
	if ((light_mask & VGI_EDGE_POS_Z) != 0u) light_local.z = min(light_local.z, 0.92);

	uint light_sub_part = 0u;
	uint light_split_mode = (light_mask & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
	if (light_split_mode == VGI_SPLIT_DIAG_UP) {
		float d = light_local.z - light_local.x;
		if (abs(d) < 0.08) {
			d = d >= 0.0 ? 0.08 : -0.08;
			light_local.z = clamp(light_local.x + d, 0.08, 0.92);
		}
		light_sub_part = d >= 0.0 ? 0u : 1u;
	} else if (light_split_mode == VGI_SPLIT_DIAG_DOWN) {
		float d = (light_local.x + light_local.z) - 1.0;
		if (abs(d) < 0.08) {
			d = d <= 0.0 ? -0.08 : 0.08;
			light_local.x = clamp(light_local.x + d * 0.5, 0.08, 0.92);
			light_local.z = clamp(light_local.z + d * 0.5, 0.08, 0.92);
		}
		light_sub_part = d <= 0.0 ? 0u : 1u;
	}

	vec3 g0 = vec3(light_cell) + light_local;
	uint packed_word = 0u;
	uint dx_dim = uint(meta.box_dims.x);
	uint dxy_dim = uint(meta.box_dims.x * meta.box_dims.y);

	for (uint k = 0u; k < 16u; k++) {
		uint cell_idx = local_word * 16u + k;
		if (cell_idx >= total_cells) {
			break;
		}
		uint lz = cell_idx / dxy_dim;
		uint rem = cell_idx - lz * dxy_dim;
		uint ly = rem / dx_dim;
		uint lx = rem - ly * dx_dim;
		ivec3 target_wc = meta.box_min + ivec3(int(lx), int(ly), int(lz));

		uint t_mask = vgi_fetch_occ_mask(target_wc, anchor_cell, dims);
		uint vis2 = 0u;

		if ((t_mask & VGI_CELL_VALID) == 0u) {
			vis2 = 3u;
		} else if ((t_mask & VGI_CELL_SOLID) != 0u) {
			vis2 = 0u;
		} else if (target_wc == light_cell) {
			if ((t_mask & VGI_DIAG_BLOCKED) != 0u && (light_split_mode == VGI_SPLIT_DIAG_UP || light_split_mode == VGI_SPLIT_DIAG_DOWN)) {
				vis2 = (light_sub_part == 0u) ? 1u : 2u;
			} else {
				vis2 = 3u;
			}
		} else {
			uint t_split_mode = (t_mask & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
			if (t_split_mode == VGI_SPLIT_DIAG_UP || t_split_mode == VGI_SPLIT_DIAG_DOWN) {
				vec3 g1_a = vec3(target_wc) + vgi_split_centroid(t_split_mode, 0u);
				vec3 g1_b = vec3(target_wc) + vgi_split_centroid(t_split_mode, 1u);
				bool ok_a = vgi_trace_grid_ray(g0, light_cell, g1_a, target_wc, anchor_cell, dims);
				bool ok_b = vgi_trace_grid_ray(g0, light_cell, g1_b, target_wc, anchor_cell, dims);
				vis2 = (ok_a ? 1u : 0u) | (ok_b ? 2u : 0u);
			} else {
				vec3 g1 = vec3(target_wc) + vec3(0.5);
				bool ok = vgi_trace_grid_ray(g0, light_cell, g1, target_wc, anchor_cell, dims);
				if (!ok) {
					vec2 horiz = vec2(g1.x - g0.x, g1.z - g0.z);
					float hlen = length(horiz);
					vec2 perp = hlen > 1e-4 ? vec2(-horiz.y, horiz.x) / hlen : vec2(1.0, 0.0);
					vec3 off = vec3(perp.x * 0.32, 0.0, perp.y * 0.32);
					vec3 g1_p = vec3(target_wc) + clamp(vec3(0.5) + off, vec3(0.12), vec3(0.88));
					vec3 g1_n = vec3(target_wc) + clamp(vec3(0.5) - off, vec3(0.12), vec3(0.88));
					ok = vgi_trace_grid_ray(g0, light_cell, g1_p, target_wc, anchor_cell, dims) ||
						 vgi_trace_grid_ray(g0, light_cell, g1_n, target_wc, anchor_cell, dims);
				}
				vis2 = ok ? 3u : 0u;
			}
		}

		packed_word |= (vis2 << (k * 2u));
	}

	light_vis_bits[meta.word_offset + local_word] = packed_word;
}
