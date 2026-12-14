// Shared SplitCellPool lookup & edge-aware L1 SH voxel sampling helpers.
// Includer must include voxel_rt_gi_common_inc.glsl and declare nearest_clamp + 3D textures/buffers first.

#ifndef VOXEL_RT_GI_SAMPLE_INC_GLSL
#define VOXEL_RT_GI_SAMPLE_INC_GLSL

// Includer must declare:
// - uniform sampler nearest_clamp;
// - uniform utexture3D edge_mask_l0, edge_mask_l1;
// - uniform texture3D sky_vis_l0, sky_vis_l1;
// - uniform texture3D sh_r_l0, sh_g_l0, sh_b_l0;
// - uniform texture3D sh_r_l1, sh_g_l1, sh_b_l1;
// - readonly buffer SplitLookupBuffer { uvec2 split_lookup[]; };
// - readonly buffer SplitPoolBuffer { FVoxelRtGiSplitEntry split_pool[]; };
// - uniform uint split_lookup_mask;

uint vgi_pack_split_key(ivec3 world_cell, uint level) {
	return uint(world_cell.x & 0x3FF) | (uint(world_cell.y & 0x3FF) << 10u) | (uint(world_cell.z & 0x3FF) << 20u) | ((level & 1u) << 30u);
}

uint vgi_lookup_split_slot(ivec3 world_cell, uint level, uint lookup_mask) {
	if (lookup_mask == 0u) {
		return 0xFFFFFFFFu;
	}
	uint key = vgi_pack_split_key(world_cell, level);
	uint idx = vgi_hash_u32(key) & lookup_mask;
	for (uint step = 0u; step < 8u; step++) {
		uvec2 entry = split_lookup[(idx + step) & lookup_mask];
		if (entry.x == key) {
			return entry.y;
		}
		if (entry.x == 0xFFFFFFFFu) {
			break;
		}
	}
	return 0xFFFFFFFFu;
}

uint vgi_fetch_edge_mask(ivec3 logical_cell, uint level, FVoxelRtGiFrameParams fp) {
	ivec3 tc = vgi_logical_to_texel(logical_cell, fp, level);
	if (level == 0u) {
		return texelFetch(usampler3D(edge_mask_l0, nearest_clamp), tc, 0).r;
	}
	return texelFetch(usampler3D(edge_mask_l1, nearest_clamp), tc, 0).r;
}

void vgi_fetch_cell_data(ivec3 logical_cell, uint level, uint sub_part, uint lookup_mask, FVoxelRtGiFrameParams fp,
		out vec4 sky_vis, out vec4 sh_r, out vec4 sh_g, out vec4 sh_b) {
	ivec3 world_cell = vgi_anchor_cell(fp, level) + logical_cell;
	if (sub_part == 1u) {
		uint slot = vgi_lookup_split_slot(world_cell, level, lookup_mask);
		if (slot != 0xFFFFFFFFu) {
			FVoxelRtGiSplitEntry s = split_pool[slot];
			sky_vis = s.sky_vis;
			sh_r = s.sh_r;
			sh_g = s.sh_g;
			sh_b = s.sh_b;
			if (sky_vis.b < 0.25) {
				uint cm = vgi_fetch_edge_mask(logical_cell, level, fp);
				float fallback_vis = ((cm & VGI_CELL_INDOOR) != 0u) ? 0.0 : 1.0;
				sky_vis = vec4(fallback_vis, 0.5, 1.0, 0.5);
			}
			return;
		}
	}
	ivec3 tc = vgi_world_to_texel(world_cell, level == 0u ? fp.dims_l0 : fp.dims_l1);
	if (level == 0u) {
		sky_vis = texelFetch(sampler3D(sky_vis_l0, nearest_clamp), tc, 0);
		sh_r = texelFetch(sampler3D(sh_r_l0, nearest_clamp), tc, 0);
		sh_g = texelFetch(sampler3D(sh_g_l0, nearest_clamp), tc, 0);
		sh_b = texelFetch(sampler3D(sh_b_l0, nearest_clamp), tc, 0);
	} else {
		sky_vis = texelFetch(sampler3D(sky_vis_l1, nearest_clamp), tc, 0);
		sh_r = texelFetch(sampler3D(sh_r_l1, nearest_clamp), tc, 0);
		sh_g = texelFetch(sampler3D(sh_g_l1, nearest_clamp), tc, 0);
		sh_b = texelFetch(sampler3D(sh_b_l1, nearest_clamp), tc, 0);
	}
	if (sky_vis.b < 0.25) {
		uint cm = vgi_fetch_edge_mask(logical_cell, level, fp);
		float fallback_vis = ((cm & VGI_CELL_INDOOR) != 0u) ? 0.0 : 1.0;
		sky_vis = vec4(fallback_vis, 0.5, 1.0, 0.5);
	}
}

bool vgi_can_reach_xz(ivec3 c0, uint m0, uint part0, ivec3 offset_xz, ivec3 dims, uint level, FVoxelRtGiFrameParams fp, out uint out_part) {
	ivec3 cn = c0 + offset_xz;
	out_part = 0u;
	if (any(lessThan(cn, ivec3(0))) || any(greaterThanEqual(cn, dims))) {
		return false;
	}
	uint mn = vgi_fetch_edge_mask(cn, level, fp);
	if ((mn & VGI_CELL_VALID) == 0u || (mn & VGI_CELL_SOLID) != 0u) {
		return false;
	}

	uint mode0 = (m0 & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
	uint moden = (mn & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;

	if (mode0 == VGI_SPLIT_DIAG_UP) {
		if (part0 == 0u && (offset_xz.x > 0 || offset_xz.z < 0)) return false;
		if (part0 == 1u && (offset_xz.x < 0 || offset_xz.z > 0)) return false;
	} else if (mode0 == VGI_SPLIT_DIAG_DOWN) {
		if (part0 == 0u && (offset_xz.x > 0 || offset_xz.z > 0)) return false;
		if (part0 == 1u && (offset_xz.x < 0 || offset_xz.z < 0)) return false;
	}

	if (moden == VGI_SPLIT_DIAG_UP) {
		if (offset_xz.x != 0 && offset_xz.z != 0) {
			return false;
		}
		out_part = (offset_xz.x > 0 || offset_xz.z < 0) ? 0u : 1u;
	} else if (moden == VGI_SPLIT_DIAG_DOWN) {
		if (offset_xz.x != 0 && offset_xz.z != 0) {
			return false;
		}
		out_part = (offset_xz.x > 0 || offset_xz.z > 0) ? 0u : 1u;
	}

	int manhattan = abs(offset_xz.x) + abs(offset_xz.z);
	if (manhattan == 0) {
		out_part = part0;
		return true;
	}
	if (manhattan == 1) {
		return !vgi_step_axis_blocked(m0, mn, offset_xz);
	}

	ivec3 step_x = ivec3(offset_xz.x, 0, 0);
	ivec3 step_z = ivec3(0, 0, offset_xz.z);
	ivec3 cx = c0 + step_x;
	ivec3 cz = c0 + step_z;
	bool ok_xz = false;
	if (all(greaterThanEqual(cx, ivec3(0))) && all(lessThan(cx, dims))) {
		uint mx = vgi_fetch_edge_mask(cx, level, fp);
		if ((mx & VGI_CELL_VALID) != 0u && (mx & VGI_CELL_SOLID) == 0u && (mx & VGI_SPLIT_MASK) == 0u) {
			ok_xz = !vgi_step_axis_blocked(m0, mx, step_x) && !vgi_step_axis_blocked(mx, mn, step_z);
		}
	}
	bool ok_zx = false;
	if (all(greaterThanEqual(cz, ivec3(0))) && all(lessThan(cz, dims))) {
		uint mz = vgi_fetch_edge_mask(cz, level, fp);
		if ((mz & VGI_CELL_VALID) != 0u && (mz & VGI_CELL_SOLID) == 0u && (mz & VGI_SPLIT_MASK) == 0u) {
			ok_zx = !vgi_step_axis_blocked(m0, mz, step_z) && !vgi_step_axis_blocked(mz, mn, step_x);
		}
	}
	return ok_xz || ok_zx;
}

bool vgi_can_reach_neighbor(ivec3 c0, uint m0, uint part0, ivec3 offset, ivec3 dims, uint level, FVoxelRtGiFrameParams fp, out uint out_part) {
	if (offset.y == 0) {
		return vgi_can_reach_xz(c0, m0, part0, offset, dims, level, fp, out_part);
	}

	out_part = 0u;
	ivec3 cn = c0 + offset;
	if (any(lessThan(cn, ivec3(0))) || any(greaterThanEqual(cn, dims))) {
		return false;
	}
	uint mn = vgi_fetch_edge_mask(cn, level, fp);
	if ((mn & VGI_CELL_VALID) == 0u || (mn & VGI_CELL_SOLID) != 0u) {
		return false;
	}
	if (abs(offset.x) + abs(offset.y) + abs(offset.z) == 1) {
		return !vgi_step_axis_blocked(m0, mn, offset);
	}

	ivec3 cy = c0 + ivec3(0, offset.y, 0);
	if (all(greaterThanEqual(cy, ivec3(0))) && all(lessThan(cy, dims))) {
		uint my = vgi_fetch_edge_mask(cy, level, fp);
		if ((my & VGI_CELL_VALID) != 0u && (my & VGI_CELL_SOLID) == 0u && (my & VGI_SPLIT_MASK) == 0u && !vgi_step_axis_blocked(m0, my, ivec3(0, offset.y, 0))) {
			return vgi_can_reach_xz(cy, my, 0u, ivec3(offset.x, 0, offset.z), dims, level, fp, out_part);
		}
	}
	return false;
}

bool vgi_sample_level(vec3 world_pos_m, vec3 world_normal, vec3 anchor_m, float cell_size_m, ivec3 dims,
		uint level, uint lookup_mask, vec3 sky_zenith, vec3 sky_horizon, FVoxelRtGiFrameParams fp, out vec3 out_sh_irr, out vec3 out_sky_irr, out uint out_center_mask) {
	vec3 grid_f = (world_pos_m - anchor_m) / cell_size_m;
	ivec3 c0 = ivec3(floor(grid_f));
	out_sh_irr = vec3(0.0);
	out_sky_irr = vec3(0.0);
	out_center_mask = 0u;

	if (any(lessThan(c0, ivec3(0))) || any(greaterThanEqual(c0, dims))) {
		return false;
	}

	uint m0 = vgi_fetch_edge_mask(c0, level, fp);
	if ((m0 & VGI_CELL_VALID) == 0u) {
		return false;
	}

	// If protruding trim/cornice pushed the sample inside a solid cell, step outward along normal or pick nearest reachable air neighbor.
	if ((m0 & VGI_CELL_SOLID) != 0u) {
		bool recovered = false;
		const float step_scales[2] = float[2](0.35, 0.75);
		for (int s = 0; s < 2; s++) {
			vec3 probe_f = (world_pos_m + world_normal * (cell_size_m * step_scales[s]) - anchor_m) / cell_size_m;
			ivec3 pc = ivec3(floor(probe_f));
			if (all(greaterThanEqual(pc, ivec3(0))) && all(lessThan(pc, dims))) {
				uint pm = vgi_fetch_edge_mask(pc, level, fp);
				if ((pm & VGI_CELL_VALID) != 0u && (pm & VGI_CELL_SOLID) == 0u) {
					grid_f = probe_f;
					c0 = pc;
					m0 = pm;
					recovered = true;
					break;
				}
			}
		}
		if (!recovered) {
			const ivec3 axial_dirs[6] = ivec3[6](
				ivec3(1, 0, 0), ivec3(-1, 0, 0),
				ivec3(0, 1, 0), ivec3(0, -1, 0),
				ivec3(0, 0, 1), ivec3(0, 0, -1)
			);
			float best_dot = -2.0;
			ivec3 best_c = c0;
			uint best_m = m0;
			for (int a = 0; a < 6; a++) {
				ivec3 nc = c0 + axial_dirs[a];
				if (any(lessThan(nc, ivec3(0))) || any(greaterThanEqual(nc, dims))) {
					continue;
				}
				uint nm = vgi_fetch_edge_mask(nc, level, fp);
				if ((nm & VGI_CELL_VALID) == 0u || (nm & VGI_CELL_SOLID) != 0u) {
					continue;
				}
				float d = dot(vec3(axial_dirs[a]), world_normal);
				if (d > best_dot) {
					best_dot = d;
					best_c = nc;
					best_m = nm;
					recovered = true;
				}
			}
			if (recovered) {
				c0 = best_c;
				m0 = best_m;
				grid_f = vec3(c0) + vec3(0.5);
			}
		}
		if (!recovered) {
			return false;
		}
	}

	out_center_mask = m0;
	vec3 local01 = grid_f - vec3(c0);
	uint part0 = vgi_resolve_sub_part(local01, world_normal.xz, m0);

	// Trilinear interpolation centered at voxel centers (+0.5).
	vec3 center_f = grid_f - vec3(0.5);
	ivec3 base = ivec3(floor(center_f));
	vec3 frac = clamp(center_f - vec3(base), vec3(0.0), vec3(1.0));

	vec4 accum_sky = vec4(0.0);
	vec4 accum_r = vec4(0.0);
	vec4 accum_g = vec4(0.0);
	vec4 accum_b = vec4(0.0);
	float weight_sum = 0.0;

	for (int i = 0; i < 8; i++) {
		ivec3 corner = base + ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
		ivec3 offset = corner - c0;
		uint target_part = 0u;
		if (!vgi_can_reach_neighbor(c0, m0, part0, offset, dims, level, fp, target_part)) {
			continue;
		}
		float w = ((i & 1) != 0 ? frac.x : (1.0 - frac.x))
			* (((i >> 1) & 1) != 0 ? frac.y : (1.0 - frac.y))
			* (((i >> 2) & 1) != 0 ? frac.z : (1.0 - frac.z));
		if (w <= 1e-4) {
			continue;
		}
		vec4 sky_v, sr, sg, sb;
		vgi_fetch_cell_data(corner, level, target_part, lookup_mask, fp, sky_v, sr, sg, sb);
		accum_sky += sky_v * w;
		accum_r += sr * w;
		accum_g += sg * w;
		accum_b += sb * w;
		weight_sum += w;
	}

	if (weight_sum <= 1e-4) {
		// Zero valid neighbor weight fallback: read exact cell/sub-part directly.
		if ((m0 & VGI_CELL_SOLID) != 0u) {
			return false;
		}
		vgi_fetch_cell_data(c0, level, part0, lookup_mask, fp, accum_sky, accum_r, accum_g, accum_b);
	} else {
		float inv_w = 1.0 / weight_sum;
		accum_sky *= inv_w;
		accum_r *= inv_w;
		accum_g *= inv_w;
		accum_b *= inv_w;
	}

	out_sh_irr = vgi_eval_sh(accum_r, accum_g, accum_b, world_normal);

	vec3 sky_dir = accum_sky.gba * 2.0 - 1.0;
	float dir_len = length(sky_dir);
	float sky_wrap = 0.65;
	if (dir_len > 1e-3) {
		sky_wrap = clamp(dot(world_normal, sky_dir / dir_len) * 0.45 + 0.55, 0.15, 1.0);
	}
	vec3 sky_col = mix(sky_horizon, sky_zenith, clamp(world_normal.y * 0.35 + 0.35, 0.0, 0.70));
	out_sky_irr = sky_col * (accum_sky.r * sky_wrap);
	return true;
}

bool vgi_try_sample_indirect_irradiance(vec3 world_pos_m, vec3 world_normal, FVoxelRtGiFrameParams fp, uint lookup_mask, out vec3 out_indirect) {
	vec3 irr_l0, sky_l0;
	uint mask_l0 = 0u;
	bool ok_l0 = vgi_sample_level(world_pos_m, world_normal, fp.anchor_l0_m, fp.cell_size_l0_m, fp.dims_l0,
			0u, lookup_mask, fp.sky_zenith_color, fp.sky_horizon_color, fp, irr_l0, sky_l0, mask_l0);
	if (ok_l0) {
		vec3 total = irr_l0 + sky_l0;
		// Disallow coarse L1 blending when inside roofed rooms or adjacent to thin walls/splits.
		bool near_wall_or_indoor = (mask_l0 & (VGI_CELL_INDOOR | VGI_SPLIT_MASK | VGI_EDGE_NEG_X | VGI_EDGE_POS_X | VGI_EDGE_NEG_Z | VGI_EDGE_POS_Z | VGI_EDGE_NEG_Y | VGI_EDGE_POS_Y)) != 0u;
		if (near_wall_or_indoor) {
			if ((mask_l0 & VGI_CELL_INDOOR) != 0u) {
				float sky_luma = dot(0.5 * (fp.sky_zenith_color + fp.sky_horizon_color), vec3(0.2126, 0.7152, 0.0722));
				float eff_min_indoor = min(fp.min_indoor_ambient, max(0.0015, sky_luma * 0.22));
				total = max(total, vec3(eff_min_indoor));
			}
			out_indirect = vgi_clamp_saturation(total, fp.indirect_saturation_limit);
			return true;
		}
		// Smooth transition near L0 boundary.
		vec3 rel = (world_pos_m - fp.anchor_l0_m) / (vec3(fp.dims_l0) * fp.cell_size_l0_m);
		vec3 edge_dist = min(rel, vec3(1.0) - rel);
		float min_edge = min(edge_dist.x, min(edge_dist.y, edge_dist.z));
		if (min_edge >= 0.08) {
			out_indirect = vgi_clamp_saturation(total, fp.indirect_saturation_limit);
			return true;
		}
		vec3 irr_l1, sky_l1;
		uint mask_l1;
		if (vgi_sample_level(world_pos_m, world_normal, fp.anchor_l1_m, fp.cell_size_l1_m, fp.dims_l1,
				1u, lookup_mask, fp.sky_zenith_color, fp.sky_horizon_color, fp, irr_l1, sky_l1, mask_l1)) {
			float blend = clamp(min_edge / 0.08, 0.0, 1.0);
			total = mix(irr_l1 + sky_l1, total, blend);
		}
		out_indirect = vgi_clamp_saturation(total, fp.indirect_saturation_limit);
		return true;
	}

	vec3 irr_l1, sky_l1;
	uint mask_l1;
	if (vgi_sample_level(world_pos_m, world_normal, fp.anchor_l1_m, fp.cell_size_l1_m, fp.dims_l1,
			1u, lookup_mask, fp.sky_zenith_color, fp.sky_horizon_color, fp, irr_l1, sky_l1, mask_l1)) {
		out_indirect = vgi_clamp_saturation(irr_l1 + sky_l1, fp.indirect_saturation_limit);
		return true;
	}
	out_indirect = mix(fp.sky_horizon_color, fp.sky_zenith_color, clamp(world_normal.y * 0.35 + 0.35, 0.0, 0.70));
	return false;
}

vec3 vgi_sample_indirect_irradiance(vec3 world_pos_m, vec3 world_normal, FVoxelRtGiFrameParams fp, uint lookup_mask) {
	vec3 result;
	vgi_try_sample_indirect_irradiance(world_pos_m, world_normal, fp, lookup_mask, result);
	return result;
}

#endif // VOXEL_RT_GI_SAMPLE_INC_GLSL
