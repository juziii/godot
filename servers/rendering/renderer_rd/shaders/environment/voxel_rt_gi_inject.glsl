#[compute]

#version 460

#VERSION_DEFINES

#ifndef MODE_COMMIT_SCATTER
#extension GL_EXT_ray_query : require
#endif

#include "voxel_rt_gi_common_inc.glsl"

#ifdef MODE_COMMIT_SCATTER

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

layout(set = 0, binding = 1, std430) restrict readonly buffer StagingBuffer {
	FVoxelRtGiStagingEntry staging[];
};

layout(set = 0, binding = 2, std430) restrict readonly buffer CounterBuffer {
	uint staging_count;
};

layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image3D sh_r_l0;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image3D sh_g_l0;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image3D sh_b_l0;
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image3D sh_r_l1;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image3D sh_g_l1;
layout(rgba16f, set = 0, binding = 8) uniform restrict writeonly image3D sh_b_l1;

layout(set = 0, binding = 9, std430) restrict buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

void main() {
	uint idx = gl_GlobalInvocationID.x;
	uint count = min(staging_count, fp.staging_capacity);
	if (idx >= count) {
		return;
	}
	FVoxelRtGiStagingEntry e = staging[idx];
	uint p = e.packed_coord;
	ivec3 cell = ivec3(int(p & 0x3FFu), int((p >> 10u) & 0x3FFu), int((p >> 20u) & 0x3FFu));
	uint level = (p >> 30u) & 1u;
	uint sub_part = (p >> 31u) & 1u;

	ivec3 tc = vgi_logical_to_texel(cell, fp, level);
	if (sub_part == 1u && e.split_slot < fp.split_pool_capacity) {
		split_pool[e.split_slot].sh_r = e.sh_r;
		split_pool[e.split_slot].sh_g = e.sh_g;
		split_pool[e.split_slot].sh_b = e.sh_b;
	} else if (level == 0u) {
		imageStore(sh_r_l0, tc, e.sh_r);
		imageStore(sh_g_l0, tc, e.sh_g);
		imageStore(sh_b_l0, tc, e.sh_b);
	} else {
		imageStore(sh_r_l1, tc, e.sh_r);
		imageStore(sh_g_l1, tc, e.sh_g);
		imageStore(sh_b_l1, tc, e.sh_b);
	}
}

#else // MODE_INJECT

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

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

layout(set = 0, binding = 5) uniform utexture3D edge_mask_l0;
layout(set = 0, binding = 6) uniform utexture3D edge_mask_l1;
layout(set = 0, binding = 7) uniform texture3D sky_vis_l0;
layout(set = 0, binding = 8) uniform texture3D sky_vis_l1;
layout(set = 0, binding = 9) uniform texture3D sh_r_l0;
layout(set = 0, binding = 10) uniform texture3D sh_g_l0;
layout(set = 0, binding = 11) uniform texture3D sh_b_l0;
layout(set = 0, binding = 12) uniform texture3D sh_r_l1;
layout(set = 0, binding = 13) uniform texture3D sh_g_l1;
layout(set = 0, binding = 14) uniform texture3D sh_b_l1;

layout(set = 0, binding = 15, std430) restrict readonly buffer SplitLookupBuffer {
	uvec2 split_lookup[];
};

layout(set = 0, binding = 16, std430) restrict readonly buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

// .x = packed_coord, .y = split_slot
layout(set = 0, binding = 17, std430) restrict readonly buffer ActiveCellBuffer {
	uvec2 active_cells[];
};

layout(set = 0, binding = 18, std430) restrict readonly buffer LocalLightBuffer {
	FVoxelRtGiLight local_lights[];
};

// Flat 8x8x8m light grid: 8 uint indices per bin (stride = 8).
layout(set = 0, binding = 19, std430) restrict readonly buffer LightGridBuffer {
	uint light_grid[];
};

layout(set = 0, binding = 20, std430) restrict writeonly buffer StagingBuffer {
	FVoxelRtGiStagingEntry staging[];
};

layout(set = 0, binding = 21, std430) restrict buffer CounterBuffer {
	uint staging_count;
};

layout(set = 0, binding = 22) uniform sampler nearest_clamp;

layout(push_constant, std430) uniform InjectPush {
	uint split_lookup_mask;
	uint active_list_count;
	uint pad0;
	uint pad1;
} push;

#include "voxel_rt_gi_trace_inc.glsl"
#include "voxel_rt_gi_sample_inc.glsl"

vec3 vgi_eval_local_lights_at(vec3 pos_m, vec3 normal, bool has_tlas) {
	if (fp.light_count == 0u || any(lessThan(fp.light_grid_dims, ivec3(1)))) {
		return vec3(0.0);
	}
	ivec3 bin = ivec3(floor((pos_m - fp.light_grid_origin_m) / max(fp.light_grid_cell_size_m, 0.5)));
	if (any(lessThan(bin, ivec3(0))) || any(greaterThanEqual(bin, fp.light_grid_dims))) {
		return vec3(0.0);
	}
	uint flat_bin = uint((bin.z * fp.light_grid_dims.y + bin.y) * fp.light_grid_dims.x + bin.x);
	uint base = flat_bin * 8u;
	vec3 total = vec3(0.0);
	for (uint slot = 0u; slot < 8u; slot++) {
		uint li = light_grid[base + slot];
		if (li >= fp.light_count) {
			break;
		}
		FVoxelRtGiLight l = local_lights[li];
		vec3 to_light = l.position_m - pos_m;
		float dist = length(to_light);
		if (dist <= 1e-4 || dist >= l.radius_m) {
			continue;
		}
		vec3 dir = to_light / dist;
		float ndotl = max(0.0, dot(normal, dir));
		if (ndotl <= 0.001) {
			continue;
		}
		// Spot cone attenuation if applicable.
		float spot_factor = 1.0;
		if ((l.flags & 1u) != 0u) {
			float cd = dot(-dir, normalize(l.direction));
			if (cd <= l.cos_outer) {
				continue;
			}
			spot_factor = clamp((cd - l.cos_outer) * l.cone_scale, 0.0, 1.0);
		}
		if (has_tlas && !vgi_trace_shadow(pos_m + normal * 0.03, dir, 0.01, max(0.02, dist - 0.04))) {
			continue;
		}
		float norm_dist = clamp(dist / max(l.radius_m, 0.001), 0.0, 1.0);
		float nd2 = norm_dist * norm_dist;
		float window = max(0.0, 1.0 - nd2 * nd2);
		float decay = l.attenuation < 0.0 ? 2.0 : max(l.attenuation, 0.0);
		float falloff = (window * window) * pow(max(dist, 0.5), -decay);
		total += l.color * (ndotl * spot_factor * falloff);
	}
	return total;
}

vec3 vgi_cell_center(ivec3 cell, uint level, uint sub_part, uint edge_mask) {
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
	uint work_idx = gl_GlobalInvocationID.x;
	if (work_idx >= fp.inject_count) {
		return;
	}
	if (push.active_list_count == 0u) {
		return;
	}
	uint list_idx = (fp.inject_start_index + work_idx) % push.active_list_count;
	uvec2 item = active_cells[list_idx];
	uint p = item.x;
	ivec3 cell = ivec3(int(p & 0x3FFu), int((p >> 10u) & 0x3FFu), int((p >> 20u) & 0x3FFu));
	uint level = (p >> 30u) & 1u;
	uint sub_part = (p >> 31u) & 1u;

	uint mask = vgi_fetch_edge_mask(cell, level, fp);
	if ((mask & VGI_CELL_SOLID) != 0u) {
		return;
	}

	vec3 origin = vgi_cell_center(cell, level, sub_part, mask);
	bool has_tlas = (floatBitsToUint(fp.camera_world_pos_and_flags.w) & (1u << 3)) != 0u;
	uint rng = vgi_hash_u32(p ^ (fp.frame_counter * 1664525u + 1013904223u));

	vec4 new_sh_r = vec4(0.0);
	vec4 new_sh_g = vec4(0.0);
	vec4 new_sh_b = vec4(0.0);

	// 8 octant-stratified uniform sphere probes per active cell (unbiased 1/(4*PI) PDF -> weight = PI/2)
	// so walls, floors, and ceilings converge smoothly with low Monte Carlo variance.
	for (uint s = 0u; s < 8u; s++) {
		float uz = vgi_rand(rng);
		float r = sqrt(max(0.0, 1.0 - uz * uz));
		float phi = (0.5 * VGI_PI) * vgi_rand(rng);
		vec3 local_dir = vec3(r * cos(phi), uz, r * sin(phi));
		vec3 dir = normalize(vec3(
			(s & 1u) != 0u ? -local_dir.x : local_dir.x,
			(s & 2u) != 0u ? -local_dir.y : local_dir.y,
			(s & 4u) != 0u ? -local_dir.z : local_dir.z
		));
		vec3 rad = vec3(0.0);

		if (has_tlas) {
			FVoxelRtGiHit hit = vgi_trace_tlas(origin, dir, 0.02, 24.0, gl_RayFlagsOpaqueEXT);
			if (hit.hit) {
				if (!hit.double_sided && dot(hit.geo_normal, dir) > 0.0) {
					rad = vec3(0.0);
				} else {
					vec3 hit_n = dot(dir, hit.normal) < 0.0 ? hit.normal : -hit.normal;
					vec3 hit_sample_pos = hit.pos_m + hit_n * 0.08;
					vec3 e_direct = vec3(0.0);
					if (fp.sun_dir.y > 0.0 && fp.sun_irradiance_scale > 0.0) {
						float ndotl = max(0.0, dot(hit_n, fp.sun_dir));
						if (ndotl > 0.001 && vgi_trace_shadow(hit.pos_m + hit_n * 0.04, fp.sun_dir, 0.02, 96.0)) {
							e_direct += fp.sun_color * (ndotl * fp.sun_irradiance_scale);
						}
					}
					e_direct += vgi_eval_local_lights_at(hit.pos_m, hit_n, true);
					vec3 l_indirect = vgi_sample_indirect_irradiance(hit_sample_pos, hit_n, fp, push.split_lookup_mask);
					// Lambertian outgoing radiance Lo = Le + (rho / PI) * E_direct + rho * L_indirect
					rad = hit.emissive + hit.albedo * (e_direct / VGI_PI + l_indirect);
					float firefly_cap = max(6.0, (fp.sun_irradiance_scale / VGI_PI + 1.0) * 4.0);
					float lum = dot(rad, vec3(0.2126, 0.7152, 0.0722));
					if (lum > firefly_cap && lum > 1e-4) {
						rad *= (firefly_cap / lum);
					}
				}
			} else {
				// Miss: SkyVis handles primary sky visibility separately.
				rad = vec3(0.0);
			}
		}

		// Accumulate uniform sphere radiance against SH basis (4 * PI / 8 samples = 0.5 * PI weight).
		vec4 basis = vgi_sh_basis(dir) * (0.5 * VGI_PI);
		new_sh_r += basis * rad.r;
		new_sh_g += basis * rad.g;
		new_sh_b += basis * rad.b;
	}

	// Read previous SH and blend smoothly via EMA (elevated when cell is marked dirty).
	vec4 prev_sky, prev_r, prev_g, prev_b;
	vgi_fetch_cell_data(cell, level, sub_part, push.split_lookup_mask, fp, prev_sky, prev_r, prev_g, prev_b);

	float ema = uintBitsToFloat(fp.sun_bounce_ema_bits);
	uint fast_ticks = (mask >> 13u) & 7u;
	if (fast_ticks > 0u) {
		ema = max(ema, 0.55);
	}
	if ((mask & VGI_CELL_VALID) == 0u) {
		ema = 1.0;
	}

	uint out_idx = atomicAdd(staging_count, 1u);
	if (out_idx < fp.staging_capacity) {
		FVoxelRtGiStagingEntry entry;
		entry.packed_coord = p;
		entry.split_slot = item.y;
		entry.skyvis_packed = 0u;
		entry.pad0 = 0u;
		entry.sh_r = mix(prev_r, new_sh_r, ema);
		entry.sh_g = mix(prev_g, new_sh_g, ema);
		entry.sh_b = mix(prev_b, new_sh_b, ema);
		staging[out_idx] = entry;
	}
}

#endif
