#[compute]

#version 460

#VERSION_DEFINES

#ifdef MODE_SP_TRACE
#extension GL_EXT_ray_query : require
#endif

#include "voxel_rt_gi_common_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

layout(push_constant, std430) uniform ScreenProbePush {
	uint tile_size;
	uint uniform_w;
	uint uniform_h;
	uint extra_param;
} push;

vec3 vgi_sp_decode_view_normal(vec4 nr) {
	float r = nr.w;
	if (r > 0.5) r = 1.0 - r;
	vec3 raw = nr.xyz * 2.0 - 1.0;
	float len2 = dot(raw, raw);
	return len2 > 1e-4 ? raw * inversesqrt(len2) : vec3(0.0, 0.0, 1.0);
}

void vgi_sp_reconstruct_pos(vec2 uv, float depth, out vec3 view_pos_m, out vec3 world_pos_m, out float linear_z_m) {
	vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
	vec4 vp = fp.inv_projection * clip;
	vp.xyz /= max(vp.w, 1e-6);
	view_pos_m = vp.xyz * fp.world_to_meters;
	linear_z_m = max(-view_pos_m.z, 0.01);
	world_pos_m = (fp.view_to_world * vec4(vp.xyz, 1.0)).xyz * fp.world_to_meters;
}

#if defined(MODE_SP_PLACE_UNIFORM)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D normal_roughness_buffer;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(rgba32f, set = 0, binding = 4) uniform restrict writeonly image2D probe_pos_out;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D probe_norm_out;
layout(rg16ui, set = 0, binding = 6) uniform restrict writeonly uimage2D probe_screen_pos_out;
layout(rg32ui, set = 0, binding = 7) uniform restrict writeonly uimage2D tile_adaptive_out;

void main() {
	ivec2 tile = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(tile, ivec2(int(push.uniform_w), int(push.uniform_h))))) {
		return;
	}

	imageStore(tile_adaptive_out, tile, uvec4(0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u));

	int ts = max(int(push.tile_size), 1);
	ivec2 base_px = tile * ts;
	ivec2 max_px = fp.half_size - ivec2(1);
	ivec2 p = clamp(base_px + vgi_tile_jitter(fp.frame_counter, uint(ts)), ivec2(0), max_px);
	vec2 uv = (vec2(p) + 0.5) / vec2(fp.half_size);
	float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;

	if (depth <= 0.0) {
		const ivec2 fallbacks[4] = ivec2[4](
			ivec2(ts / 2, ts / 2),
			ivec2(1, 1),
			ivec2(max(1, ts - 2), max(1, ts - 2)),
			ivec2(1, max(1, ts - 2))
		);
		for (int i = 0; i < 4; i++) {
			ivec2 fp_px = clamp(base_px + fallbacks[i], ivec2(0), max_px);
			vec2 fp_uv = (vec2(fp_px) + 0.5) / vec2(fp.half_size);
			float d = textureLod(sampler2D(depth_buffer, nearest_clamp), fp_uv, 0.0).r;
			if (d > 0.0) {
				p = fp_px;
				uv = fp_uv;
				depth = d;
				break;
			}
		}
	}

	if (depth <= 0.0) {
		imageStore(probe_pos_out, tile, vec4(0.0));
		imageStore(probe_norm_out, tile, vec4(0.0));
		imageStore(probe_screen_pos_out, tile, uvec4(0u));
		return;
	}

	vec3 view_pos_m, world_pos_m;
	float linear_z_m;
	vgi_sp_reconstruct_pos(uv, depth, view_pos_m, world_pos_m, linear_z_m);
	vec3 view_n = vgi_sp_decode_view_normal(textureLod(sampler2D(normal_roughness_buffer, nearest_clamp), uv, 0.0));
	vec3 world_n = normalize(mat3(fp.view_to_world) * view_n);

	vec3 cam_pos_m = fp.camera_world_pos_and_flags.xyz * fp.world_to_meters;
	vec3 view_dir = normalize(cam_pos_m - world_pos_m);
	if (dot(world_n, view_dir) < 0.0) {
		world_n = normalize(mix(world_n, view_dir, 0.25));
	}

	imageStore(probe_pos_out, tile, vec4(world_pos_m, linear_z_m));
	imageStore(probe_norm_out, tile, vec4(world_n, 1.0));
	imageStore(probe_screen_pos_out, tile, uvec4(uint(p.x), uint(p.y), 0u, 0u));
}

#elif defined(MODE_SP_PLACE_ADAPTIVE)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D normal_roughness_buffer;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(rgba32f, set = 0, binding = 4) uniform image2D probe_pos_io;
layout(rgba16f, set = 0, binding = 5) uniform image2D probe_norm_io;
layout(rg16ui, set = 0, binding = 6) uniform uimage2D probe_screen_pos_io;
layout(rg32ui, set = 0, binding = 7) uniform restrict writeonly uimage2D tile_adaptive_out;
layout(set = 0, binding = 8, std430) buffer AdaptiveCounterBuffer {
	uint count;
	uint pad0;
	uint pad1;
	uint pad2;
} adaptive_counter;

void main() {
	ivec2 tile = ivec2(gl_GlobalInvocationID.xy);
	ivec2 ugrid = ivec2(int(push.uniform_w), int(push.uniform_h));
	if (any(greaterThanEqual(tile, ugrid))) {
		return;
	}

	int ts = max(int(push.tile_size), 1);
	ivec2 base_px = tile * ts;
	ivec2 max_px = fp.half_size - ivec2(1);

	vec3 u_pos[4];
	float u_z[4];
	vec3 u_norm[4];
	bool u_valid[4];
	const ivec2 corner_offs[4] = ivec2[4](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));
	for (int c = 0; c < 4; c++) {
		ivec2 ct = tile + corner_offs[c];
		if (ct.x >= ugrid.x || ct.y >= ugrid.y) {
			u_valid[c] = false;
			continue;
		}
		vec4 pz = imageLoad(probe_pos_io, ct);
		if (pz.w <= 0.0) {
			u_valid[c] = false;
			continue;
		}
		u_pos[c] = pz.xyz;
		u_z[c] = pz.w;
		u_norm[c] = imageLoad(probe_norm_io, ct).xyz;
		u_valid[c] = true;
	}

	vec3 ap_pos_arr[2];
	float ap_z_arr[2];
	vec3 ap_norm_arr[2];
	uint slots[2] = uint[2](0xFFFFFFFFu, 0xFFFFFFFFu);
	uint placed = 0u;

	uint max_slots = push.uniform_w * push.extra_param;
	vec3 cam_pos_m = fp.camera_world_pos_and_flags.xyz * fp.world_to_meters;

	for (uint q = 0u; q < 4u && placed < 2u; q++) {
		uint qi = (q + (fp.frame_counter & 3u)) & 3u;
		ivec2 sub_off = ivec2(int(qi & 1u), int(qi >> 1u)) * max(1, ts / 2) + ivec2(max(0, ts / 4));
		ivec2 p = clamp(base_px + sub_off, ivec2(0), max_px);
		vec2 uv = (vec2(p) + 0.5) / vec2(fp.half_size);
		float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;
		if (depth <= 0.0) {
			continue;
		}

		vec3 view_pos_m, p_pos;
		float p_z;
		vgi_sp_reconstruct_pos(uv, depth, view_pos_m, p_pos, p_z);
		vec3 view_n = vgi_sp_decode_view_normal(textureLod(sampler2D(normal_roughness_buffer, nearest_clamp), uv, 0.0));
		vec3 p_n = normalize(mat3(fp.view_to_world) * view_n);
		vec3 view_dir = normalize(cam_pos_m - p_pos);
		if (dot(p_n, view_dir) < 0.0) {
			p_n = normalize(mix(p_n, view_dir, 0.25));
		}

		bool covered = false;
		for (int c = 0; c < 4; c++) {
			if (!u_valid[c]) {
				continue;
			}
			float plane_d = abs(dot(p_pos - u_pos[c], u_norm[c]));
			if (plane_d < max(u_z[c] * 0.05, 0.14) && dot(p_n, u_norm[c]) > 0.75) {
				covered = true;
				break;
			}
		}
		if (!covered) {
			for (uint a = 0u; a < placed; a++) {
				float plane_d = abs(dot(p_pos - ap_pos_arr[a], ap_norm_arr[a]));
				if (plane_d < max(ap_z_arr[a] * 0.05, 0.14) && dot(p_n, ap_norm_arr[a]) > 0.75) {
					covered = true;
					break;
				}
			}
		}

		if (!covered) {
			uint slot = atomicAdd(adaptive_counter.count, 1u);
			if (slot < max_slots) {
				ivec2 ap_coord = ivec2(int(slot % push.uniform_w), int(push.uniform_h + slot / push.uniform_w));
				imageStore(probe_pos_io, ap_coord, vec4(p_pos, p_z));
				imageStore(probe_norm_io, ap_coord, vec4(p_n, 1.0));
				imageStore(probe_screen_pos_io, ap_coord, uvec4(uint(p.x), uint(p.y), 0u, 0u));
				slots[placed] = slot;
				ap_pos_arr[placed] = p_pos;
				ap_z_arr[placed] = p_z;
				ap_norm_arr[placed] = p_n;
				placed++;
			}
		}
	}

	if (placed > 0u) {
		imageStore(tile_adaptive_out, tile, uvec4(slots[0], slots[1], 0u, 0u));
	}
}

#elif defined(MODE_SP_TRACE)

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

#include "voxel_rt_gi_trace_inc.glsl"

layout(set = 0, binding = 5) uniform sampler nearest_clamp;
layout(set = 0, binding = 6) uniform utexture3D edge_mask_l0;
layout(set = 0, binding = 7) uniform utexture3D edge_mask_l1;
layout(set = 0, binding = 8) uniform texture3D sky_vis_l0;
layout(set = 0, binding = 9) uniform texture3D sky_vis_l1;
layout(set = 0, binding = 10) uniform texture3D sh_r_l0;
layout(set = 0, binding = 11) uniform texture3D sh_g_l0;
layout(set = 0, binding = 12) uniform texture3D sh_b_l0;
layout(set = 0, binding = 13) uniform texture3D sh_r_l1;
layout(set = 0, binding = 14) uniform texture3D sh_g_l1;
layout(set = 0, binding = 15) uniform texture3D sh_b_l1;

layout(set = 0, binding = 16, std430) restrict readonly buffer SplitLookupBuffer {
	uvec2 split_lookup[];
};

layout(set = 0, binding = 17, std430) restrict readonly buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

#include "voxel_rt_gi_sample_inc.glsl"

layout(set = 0, binding = 18, std430) restrict readonly buffer LocalLightBuffer {
	FVoxelRtGiLight local_lights[];
};

layout(set = 0, binding = 19, std430) restrict readonly buffer LightGridBuffer {
	uint light_grid[];
};

layout(set = 0, binding = 20) uniform texture2D probe_pos;
layout(set = 0, binding = 21) uniform texture2D probe_norm;

layout(set = 0, binding = 22, std430) restrict readonly buffer AdaptiveCounterBuffer {
	uint count;
	uint pad0;
	uint pad1;
	uint pad2;
} adaptive_counter;

layout(rgba16f, set = 0, binding = 23) uniform restrict writeonly image2D probe_rad_out;

vec3 vgi_sp_eval_local_lights(vec3 pos_m, vec3 normal) {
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
		float spot_factor = 1.0;
		if ((l.flags & 1u) != 0u) {
			float cd = dot(-dir, normalize(l.direction));
			if (cd <= l.cos_outer) {
				continue;
			}
			spot_factor = clamp((cd - l.cos_outer) * l.cone_scale, 0.0, 1.0);
		}
		if (!vgi_trace_shadow(pos_m + normal * 0.04, dir, 0.01, max(0.02, dist - 0.05))) {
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

void main() {
	ivec2 probe_coord = ivec2(gl_WorkGroupID.xy);
	ivec2 oct_coord = ivec2(gl_LocalInvocationID.xy);
	ivec2 atlas_px = probe_coord * 8 + oct_coord;

	if (probe_coord.y >= int(push.uniform_h)) {
		uint slot = uint(probe_coord.y - int(push.uniform_h)) * push.uniform_w + uint(probe_coord.x);
		if (slot >= adaptive_counter.count) {
			imageStore(probe_rad_out, atlas_px, vec4(0.0, 0.0, 0.0, -1.0));
			return;
		}
	}

	vec4 p_pos_z = texelFetch(sampler2D(probe_pos, nearest_clamp), probe_coord, 0);
	if (p_pos_z.w <= 0.0) {
		imageStore(probe_rad_out, atlas_px, vec4(0.0, 0.0, 0.0, -1.0));
		return;
	}
	vec3 probe_n = normalize(texelFetch(sampler2D(probe_norm, nearest_clamp), probe_coord, 0).xyz);

	float j0 = vgi_ign(vec2(probe_coord) + vec2(oct_coord) * 0.125, fp.frame_counter);
	float j1 = fract(j0 * 1.6180339 + float((uint(oct_coord.x) * 7u + uint(oct_coord.y) * 13u + fp.frame_counter) & 15u) * 0.0625);
	vec2 sub_j = mix(vec2(0.15), vec2(0.85), vec2(j0, j1));
	vec3 dir = vgi_oct_uv_to_dir((vec2(oct_coord) + sub_j) / 8.0);

	if (dot(dir, probe_n) < -0.25) {
		imageStore(probe_rad_out, atlas_px, vec4(0.0, 0.0, 0.0, -1.0));
		return;
	}

	vec3 cam_pos_m = fp.camera_world_pos_and_flags.xyz * fp.world_to_meters;
	vec3 view_dir = normalize(cam_pos_m - p_pos_z.xyz);
	vec3 ray_origin = p_pos_z.xyz + probe_n * 0.07 + view_dir * 0.04;

	FVoxelRtGiHit hit = vgi_trace_tlas(ray_origin, dir, 0.06, 36.0, gl_RayFlagsOpaqueEXT);
	if (hit.hit) {
		bool exiting_solid = (!hit.double_sided && dot(hit.geo_normal, dir) > 0.0 && hit.t < 0.35);
		bool clipped_own_wall = (hit.t < 0.28 && dot(probe_n, dir) > 0.08 && abs(dot(hit.geo_normal, probe_n)) > 0.80);
		if (exiting_solid || clipped_own_wall) {
			float prev_t = hit.t + 0.03;
			FVoxelRtGiHit retry = vgi_trace_tlas(hit.pos_m + dir * 0.03, dir, 0.02, max(0.5, 36.0 - prev_t), gl_RayFlagsOpaqueEXT);
			if (retry.hit) {
				retry.t += prev_t;
			}
			hit = retry;
		}
	}

	vec3 rad;
	float hit_dist;
	if (hit.hit) {
		vec3 hit_n = dot(dir, hit.normal) < 0.0 ? hit.normal : -hit.normal;
		vec3 e_direct = vec3(0.0);
		if (fp.sun_dir.y > 0.0 && fp.sun_irradiance_scale > 0.0) {
			float ndotl = max(0.0, dot(hit_n, fp.sun_dir));
			if (ndotl > 0.001 && vgi_trace_shadow(hit.pos_m + hit_n * 0.05, fp.sun_dir, 0.02, 96.0)) {
				e_direct += fp.sun_color * (ndotl * fp.sun_irradiance_scale);
			}
		}
		e_direct += vgi_sp_eval_local_lights(hit.pos_m, hit_n);
		vec3 l_indirect = vgi_sample_indirect_irradiance(hit.pos_m + hit_n * 0.08, hit_n, fp, push.extra_param);
		rad = hit.emissive + hit.albedo * (e_direct / VGI_PI + l_indirect);
		hit_dist = clamp(hit.t, 0.05, 36.0);
	} else {
		rad = mix(fp.sky_horizon_color, fp.sky_zenith_color, clamp(dir.y, 0.0, 1.0));
		hit_dist = 36.0;
	}

	float firefly_cap = max(6.0, (fp.sun_irradiance_scale / VGI_PI + 1.0) * 4.0);
	float lum = dot(rad, vec3(0.2126, 0.7152, 0.0722));
	if (lum > firefly_cap && lum > 1e-4) {
		rad *= (firefly_cap / lum);
	}

	imageStore(probe_rad_out, atlas_px, vec4(max(rad, vec3(0.0)), hit_dist));
}

#elif defined(MODE_SP_FILTER)

layout(set = 0, binding = 1) uniform texture2D probe_rad_in;
layout(set = 0, binding = 2) uniform texture2D probe_pos;
layout(set = 0, binding = 3) uniform texture2D probe_norm;
layout(set = 0, binding = 4) uniform utexture2D probe_screen_pos;
layout(set = 0, binding = 5) uniform sampler nearest_clamp;
layout(set = 0, binding = 6, std430) restrict readonly buffer AdaptiveCounterBuffer {
	uint count;
	uint pad0;
	uint pad1;
	uint pad2;
} adaptive_counter;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image2D probe_rad_out;

void main() {
	ivec2 probe_coord = ivec2(gl_WorkGroupID.xy);
	ivec2 oct_coord = ivec2(gl_LocalInvocationID.xy);
	ivec2 atlas_px = probe_coord * 8 + oct_coord;

	vec4 c_rad = texelFetch(sampler2D(probe_rad_in, nearest_clamp), atlas_px, 0);
	if (probe_coord.y >= int(push.uniform_h)) {
		uint slot = uint(probe_coord.y - int(push.uniform_h)) * push.uniform_w + uint(probe_coord.x);
		if (slot >= adaptive_counter.count) {
			imageStore(probe_rad_out, atlas_px, vec4(0.0, 0.0, 0.0, -1.0));
			return;
		}
	}

	vec4 p_pos_z = texelFetch(sampler2D(probe_pos, nearest_clamp), probe_coord, 0);
	if (p_pos_z.w <= 0.0 || c_rad.a < 0.0) {
		imageStore(probe_rad_out, atlas_px, c_rad);
		return;
	}

	vec3 p_pos = p_pos_z.xyz;
	float p_z = p_pos_z.w;
	vec3 p_n = normalize(texelFetch(sampler2D(probe_norm, nearest_clamp), probe_coord, 0).xyz);
	vec3 dir = vgi_oct_uv_to_dir((vec2(oct_coord) + 0.5) / 8.0);

	ivec2 ugrid = ivec2(int(push.uniform_w), int(push.uniform_h));
	ivec2 base_tile = probe_coord;
	if (probe_coord.y >= ugrid.y) {
		uvec2 sp_px = texelFetch(usampler2D(probe_screen_pos, nearest_clamp), probe_coord, 0).xy;
		base_tile = clamp(ivec2(sp_px) / max(int(push.tile_size), 1), ivec2(0), ugrid - ivec2(1));
	}

	const ivec2 offs_all[8] = ivec2[8](
		ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1),
		ivec2(-1, -1), ivec2(1, -1), ivec2(-1, 1), ivec2(1, 1)
	);
	int nb_count = (push.extra_param == 2u) ? 4 : 8;
	int step_tiles = (push.extra_param == 1u) ? 2 : 1;

	vec3 sum_rad = c_rad.rgb;
	float sum_dist = c_rad.a;
	float sum_w = 1.0;

	for (int i = 0; i < nb_count; i++) {
		ivec2 nb_coord = base_tile + offs_all[i] * step_tiles;
		if (any(lessThan(nb_coord, ivec2(0))) || any(greaterThanEqual(nb_coord, ugrid))) {
			continue;
		}
		vec4 nb_pos_z = texelFetch(sampler2D(probe_pos, nearest_clamp), nb_coord, 0);
		if (nb_pos_z.w <= 0.0) {
			continue;
		}
		vec4 nb_rad = texelFetch(sampler2D(probe_rad_in, nearest_clamp), nb_coord * 8 + oct_coord, 0);
		if (nb_rad.a < 0.0) {
			continue;
		}
		vec3 nb_n = normalize(texelFetch(sampler2D(probe_norm, nearest_clamp), nb_coord, 0).xyz);
		vec3 delta_pos = nb_pos_z.xyz - p_pos;
		float plane_d = max(abs(dot(delta_pos, p_n)), abs(dot(delta_pos, nb_n)));
		float w_plane = clamp(1.0 - plane_d / max(p_z * 0.04, 0.12), 0.0, 1.0);
		if (w_plane <= 1e-3) {
			continue;
		}
		float w_norm = smoothstep(0.65, 0.95, dot(p_n, nb_n));
		if (w_norm <= 1e-3) {
			continue;
		}

		float clamped_nb_dist = min(nb_rad.a, c_rad.a);
		vec3 to_nb_hit = (nb_pos_z.xyz + dir * clamped_nb_dist) - p_pos;
		float hit_len = length(to_nb_hit);
		float cos_ang = hit_len > 1e-4 ? dot(to_nb_hit / hit_len, dir) : 1.0;
		float w_angle = smoothstep(0.965, 0.995, cos_ang);
		float w = w_plane * w_norm * w_angle;
		if (w <= 1e-4) {
			continue;
		}
		sum_rad += nb_rad.rgb * w;
		sum_dist += nb_rad.a * w;
		sum_w += w;
	}

	imageStore(probe_rad_out, atlas_px, vec4(sum_rad / sum_w, sum_dist / sum_w));
}

#elif defined(MODE_SP_CONVERT_IRR)

layout(set = 0, binding = 1) uniform texture2D probe_rad_in;
layout(set = 0, binding = 2) uniform texture2D probe_pos;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(set = 0, binding = 4, std430) restrict readonly buffer AdaptiveCounterBuffer {
	uint count;
	uint pad0;
	uint pad1;
	uint pad2;
} adaptive_counter;
layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D probe_irr_out;

shared vec4 s_rad[64];
shared vec3 s_dir[64];
shared vec3 s_irr[6][6];

void main() {
	ivec2 probe_coord = ivec2(gl_WorkGroupID.xy);
	ivec2 oct_coord = ivec2(gl_LocalInvocationID.xy);
	ivec2 atlas_px = probe_coord * 8 + oct_coord;

	bool valid = true;
	if (probe_coord.y >= int(push.uniform_h)) {
		uint slot = uint(probe_coord.y - int(push.uniform_h)) * push.uniform_w + uint(probe_coord.x);
		if (slot >= adaptive_counter.count) {
			valid = false;
		}
	}
	if (valid) {
		vec4 pz = texelFetch(sampler2D(probe_pos, nearest_clamp), probe_coord, 0);
		if (pz.w <= 0.0) {
			valid = false;
		}
	}
	if (!valid) {
		imageStore(probe_irr_out, atlas_px, vec4(0.0));
		return;
	}

	uint tid = gl_LocalInvocationIndex;
	s_rad[tid] = texelFetch(sampler2D(probe_rad_in, nearest_clamp), atlas_px, 0);
	s_dir[tid] = vgi_oct_uv_to_dir((vec2(oct_coord) + 0.5) / 8.0);
	barrier();

	if (oct_coord.x >= 1 && oct_coord.x <= 6 && oct_coord.y >= 1 && oct_coord.y <= 6) {
		int ix = oct_coord.x - 1;
		int iy = oct_coord.y - 1;
		vec3 n_tex = vgi_oct_uv_to_dir((vec2(ix, iy) + 0.5) / 6.0);
		vec3 irr_num = vec3(0.0);
		float irr_den = 0.0;
		for (uint k = 0u; k < 64u; k++) {
			vec4 rk = s_rad[k];
			if (rk.a >= 0.0) {
				float c = max(0.0, dot(s_dir[k], n_tex));
				if (c > 0.0) {
					irr_num += rk.rgb * c;
					irr_den += c;
				}
			}
		}
		s_irr[iy][ix] = irr_den > 1e-4 ? (irr_num / irr_den) : vec3(0.0);
	}
	barrier();

	ivec2 w = oct_coord - ivec2(1);
	bool out_x = (w.x < 0) || (w.x >= 6);
	bool out_y = (w.y < 0) || (w.y >= 6);
	if (out_x && out_y) {
		w.x = (w.x < 0) ? 5 : 0;
		w.y = (w.y < 0) ? 5 : 0;
	} else if (out_x) {
		w.x = (w.x < 0) ? 0 : 5;
		w.y = 5 - w.y;
	} else if (out_y) {
		w.y = (w.y < 0) ? 0 : 5;
		w.x = 5 - w.x;
	}

	imageStore(probe_irr_out, atlas_px, vec4(s_irr[w.y][w.x], 1.0));
}

#elif defined(MODE_SP_SHORT_RANGE_AO)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D normal_roughness_buffer;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(rgba8, set = 0, binding = 4) uniform restrict writeonly image2D gi_short_ao_out;

float vgi_gtao_integrate_pos(float h, float n) {
	return 0.25 * (-cos(2.0 * h - n) + cos(n) + 2.0 * h * sin(n));
}

float vgi_gtao_integrate_neg(float h, float n) {
	return 0.25 * (-cos(-2.0 * h + n) + cos(n) - 2.0 * h * sin(n));
}

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
	float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;
	if (depth <= 0.0) {
		imageStore(gi_short_ao_out, pix, vec4(0.5, 1.0, 0.5, 1.0));
		return;
	}

	vec3 view_pos_m, world_pos_m;
	float linear_z_m;
	vgi_sp_reconstruct_pos(uv, depth, view_pos_m, world_pos_m, linear_z_m);
	vec3 view_n = vgi_sp_decode_view_normal(textureLod(sampler2D(normal_roughness_buffer, nearest_clamp), uv, 0.0));
	vec3 world_n = normalize(mat3(fp.view_to_world) * view_n);

	vec3 v_dir = normalize(-view_pos_m);
	if (dot(view_n, v_dir) < 0.0) {
		view_n = normalize(mix(view_n, v_dir, 0.25));
	}

	const float R = 0.65;
	float proj_scale = abs(fp.projection[1][1]) * 0.5 * float(fp.half_size.y);
	float radius_px = clamp((R * proj_scale) / max(linear_z_m, 0.1), 4.0, 18.0);
	float ign = vgi_ign(vec2(pix), fp.frame_counter);

	uint num_slices = max(push.extra_param, 2u);
	float ao_occ_sum = 0.0;
	float ao_unocc_sum = 0.0;
	vec3 bent_view_accum = vec3(0.0);

	vec2 uv_step_base = 1.0 / vec2(fp.half_size);

	for (uint s = 0u; s < num_slices; s++) {
		float phi = (float(s) + ign) * (VGI_PI / float(num_slices));
		vec2 dir_px = vec2(cos(phi), sin(phi));

		vec4 p0 = fp.inv_projection * vec4(uv * 2.0 - 1.0, 0.5, 1.0);
		p0.xyz /= max(p0.w, 1e-6);
		vec4 p1 = fp.inv_projection * vec4(uv * 2.0 - 1.0 + dir_px * 0.02, 0.5, 1.0);
		p1.xyz /= max(p1.w, 1e-6);
		vec3 slice_dir_v = normalize(p1.xyz - p0.xyz);
		vec3 axis_v = normalize(slice_dir_v - v_dir * dot(slice_dir_v, v_dir));
		vec3 slice_plane_n = normalize(cross(axis_v, v_dir));

		vec3 proj_n = view_n - slice_plane_n * dot(view_n, slice_plane_n);
		float proj_n_len = max(length(proj_n), 1e-4);
		vec3 proj_n_dir = proj_n / proj_n_len;
		float n_angle = atan(dot(proj_n_dir, axis_v), clamp(dot(proj_n_dir, v_dir), -1.0, 1.0));
		n_angle = clamp(n_angle, -0.49 * VGI_PI, 0.49 * VGI_PI);

		float h1_max = min(VGI_PI, n_angle + 0.5 * VGI_PI);
		float h2_min = max(-VGI_PI, n_angle - 0.5 * VGI_PI);
		float cos_h1 = cos(h1_max);
		float cos_h2 = cos(h2_min);

		float jitter_step = fract(ign * 1.6180339 + float(s) * 0.381966);
		for (int step_i = 0; step_i < 4; step_i++) {
			float frac = (float(step_i) + 0.25 + 0.5 * jitter_step) / 4.0;
			float offset_px = max(1.0, frac * radius_px);

			// +1 side
			{
				vec2 suv = uv + dir_px * offset_px * uv_step_base;
				if (all(greaterThanEqual(suv, vec2(0.0))) && all(lessThan(suv, vec2(1.0)))) {
					float sd = textureLod(sampler2D(depth_buffer, nearest_clamp), suv, 0.0).r;
					if (sd > 0.0) {
						vec3 sv_pos, sw_pos;
						float sz;
						vgi_sp_reconstruct_pos(suv, sd, sv_pos, sw_pos, sz);
						vec3 delta = sv_pos - view_pos_m;
						float dist = length(delta);
						if (dist > 0.01 && dist < R * 1.35) {
							float falloff = clamp(1.0 - (dist / (R * 1.35)) * (dist / (R * 1.35)), 0.0, 1.0);
							float c = dot(delta / dist, v_dir);
							c = mix(cos_h1, c, falloff);
							cos_h1 = max(cos_h1, c);
						}
					}
				}
			}

			// -1 side
			{
				vec2 suv = uv - dir_px * offset_px * uv_step_base;
				if (all(greaterThanEqual(suv, vec2(0.0))) && all(lessThan(suv, vec2(1.0)))) {
					float sd = textureLod(sampler2D(depth_buffer, nearest_clamp), suv, 0.0).r;
					if (sd > 0.0) {
						vec3 sv_pos, sw_pos;
						float sz;
						vgi_sp_reconstruct_pos(suv, sd, sv_pos, sw_pos, sz);
						vec3 delta = sv_pos - view_pos_m;
						float dist = length(delta);
						if (dist > 0.01 && dist < R * 1.35) {
							float falloff = clamp(1.0 - (dist / (R * 1.35)) * (dist / (R * 1.35)), 0.0, 1.0);
							float c = dot(delta / dist, v_dir);
							c = mix(cos_h2, c, falloff);
							cos_h2 = max(cos_h2, c);
						}
					}
				}
			}
		}

		float h1 = min(acos(clamp(cos_h1, -1.0, 1.0)), n_angle + 0.5 * VGI_PI);
		float h2 = max(-acos(clamp(cos_h2, -1.0, 1.0)), n_angle - 0.5 * VGI_PI);

		float vis_occ = vgi_gtao_integrate_pos(h1, n_angle) + vgi_gtao_integrate_neg(h2, n_angle);
		float vis_unocc = vgi_gtao_integrate_pos(h1_max, n_angle) + vgi_gtao_integrate_neg(h2_min, n_angle);
		ao_occ_sum += proj_n_len * max(0.0, vis_occ);
		ao_unocc_sum += proj_n_len * max(1e-4, vis_unocc);

		float mid_ang = 0.5 * (h1 + h2);
		vec3 mid_dir = v_dir * cos(mid_ang) + axis_v * sin(mid_ang);
		bent_view_accum += mid_dir * (proj_n_len * clamp(vis_occ / max(vis_unocc, 1e-4), 0.1, 1.0));
	}

	float raw_ao = ao_unocc_sum > 1e-4 ? clamp(ao_occ_sum / ao_unocc_sum, 0.0, 1.0) : 1.0;
	float ao = clamp(mix(1.0, raw_ao, 0.85), 0.18, 1.0);
	float bent_len = length(bent_view_accum);
	vec3 bent_world_n = bent_len > 1e-4 ? normalize(mat3(fp.view_to_world) * (bent_view_accum / bent_len)) : world_n;
	if (dot(bent_world_n, world_n) < 0.0) {
		bent_world_n = world_n;
	} else {
		bent_world_n = normalize(mix(world_n, bent_world_n, 0.75));
	}

	imageStore(gi_short_ao_out, pix, vec4(bent_world_n * 0.5 + 0.5, ao));
}

#elif defined(MODE_SP_INTEGRATE)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D normal_roughness_buffer;
layout(set = 0, binding = 3) uniform texture2D probe_irr_atlas;
layout(set = 0, binding = 4) uniform texture2D probe_pos;
layout(set = 0, binding = 5) uniform texture2D probe_norm;
layout(set = 0, binding = 6) uniform utexture2D probe_screen_pos;
layout(set = 0, binding = 7) uniform utexture2D tile_adaptive;
layout(set = 0, binding = 8) uniform texture2D gi_short_ao;
layout(set = 0, binding = 9) uniform utexture3D edge_mask_l0;
layout(set = 0, binding = 10) uniform sampler nearest_clamp;
layout(set = 0, binding = 11) uniform sampler linear_clamp;
layout(rgba16f, set = 0, binding = 12) uniform restrict writeonly image2D gi_raw_out;
layout(rgba16f, set = 0, binding = 13) uniform restrict writeonly image2D gbuf_cur_out;

vec3 vgi_sample_probe_irr(ivec2 probe_coord, vec3 dir) {
	vec2 oct_uv = vgi_dir_to_oct_uv(dir);
	vec2 atlas_px = vec2(probe_coord * 8) + vec2(1.0) + oct_uv * 6.0;
	vec2 atlas_uv = atlas_px / vec2(float(push.uniform_w * 8u), float(push.extra_param * 8u));
	return textureLod(sampler2D(probe_irr_atlas, linear_clamp), atlas_uv, 0.0).rgb;
}

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
	float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;
	if (depth <= 0.0) {
		imageStore(gi_raw_out, pix, vec4(0.0));
		imageStore(gbuf_cur_out, pix, vec4(0.0));
		return;
	}

	vec3 view_pos_m, world_pos_m;
	float linear_z_m;
	vgi_sp_reconstruct_pos(uv, depth, view_pos_m, world_pos_m, linear_z_m);
	vec3 view_n = vgi_sp_decode_view_normal(textureLod(sampler2D(normal_roughness_buffer, nearest_clamp), uv, 0.0));
	vec3 world_n = normalize(mat3(fp.view_to_world) * view_n);

	imageStore(gbuf_cur_out, pix, vec4(world_n, linear_z_m));

	vec4 sao = texelFetch(sampler2D(gi_short_ao, nearest_clamp), pix, 0);
	vec3 bent_raw = sao.xyz * 2.0 - 1.0;
	float bent_len = length(bent_raw);
	vec3 bent_n = (bent_len > 1e-3 && dot(bent_raw, world_n) > 0.0) ? (bent_raw / bent_len) : world_n;
	float ao = clamp(sao.a, 0.0, 1.0);

	int ts = max(int(push.tile_size), 1);
	ivec2 jitter = vgi_tile_jitter(fp.frame_counter, uint(ts));
	vec2 probe_f = (vec2(pix) - vec2(jitter)) / float(ts);
	ivec2 base_tile = ivec2(floor(probe_f));
	vec2 frac = clamp(probe_f - vec2(base_tile), vec2(0.0), vec2(1.0));
	ivec2 ugrid = ivec2(int(push.uniform_w), int(push.uniform_h));

	float max_plane = max(linear_z_m * 0.05, 0.14);
	vec3 irr_sum = vec3(0.0);
	float w_sum = 0.0;

	ivec2 best_fallback_coord = ivec2(-1);
	float best_fallback_plane = 1e9;

	const ivec2 offs[4] = ivec2[4](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));
	float bws[4] = float[4](
		(1.0 - frac.x) * (1.0 - frac.y),
		frac.x * (1.0 - frac.y),
		(1.0 - frac.x) * frac.y,
		frac.x * frac.y
	);

	for (int i = 0; i < 4; i++) {
		ivec2 tc = clamp(base_tile + offs[i], ivec2(0), ugrid - ivec2(1));
		vec4 pz = texelFetch(sampler2D(probe_pos, nearest_clamp), tc, 0);
		if (pz.w <= 0.0) {
			continue;
		}
		vec3 pn = normalize(texelFetch(sampler2D(probe_norm, nearest_clamp), tc, 0).xyz);
		float ndot = max(dot(world_n, pn), 0.0);
		float plane_d = abs(dot(pz.xyz - world_pos_m, world_n));

		float score = plane_d + (1.0 - ndot) * 2.0;
		if (score < best_fallback_plane) {
			best_fallback_plane = score;
			best_fallback_coord = tc;
		}

		float w_plane = clamp(1.0 - plane_d / max_plane, 0.0, 1.0);
		w_plane *= w_plane;
		float w_norm = ndot * ndot;
		w_norm *= w_norm;
		float w = max(bws[i], 1e-4) * w_plane * w_norm;
		if (w <= 1e-4) {
			continue;
		}
		irr_sum += vgi_sample_probe_irr(tc, bent_n) * w;
		w_sum += w;
	}

	if (w_sum < 0.25) {
		for (int i = 0; i < 4; i++) {
			ivec2 tc = clamp(base_tile + offs[i], ivec2(0), ugrid - ivec2(1));
			uvec2 ad = texelFetch(usampler2D(tile_adaptive, nearest_clamp), tc, 0).xy;
			for (int k = 0; k < 2; k++) {
				uint slot = (k == 0) ? ad.x : ad.y;
				if (slot == 0xFFFFFFFFu) {
					continue;
				}
				ivec2 ap_coord = ivec2(int(slot % push.uniform_w), int(push.uniform_h + slot / push.uniform_w));
				if (ap_coord.y >= int(push.extra_param)) {
					continue;
				}
				vec4 pz = texelFetch(sampler2D(probe_pos, nearest_clamp), ap_coord, 0);
				if (pz.w <= 0.0) {
					continue;
				}
				vec3 pn = normalize(texelFetch(sampler2D(probe_norm, nearest_clamp), ap_coord, 0).xyz);
				float ndot = max(dot(world_n, pn), 0.0);
				float plane_d = abs(dot(pz.xyz - world_pos_m, world_n));

				float score = plane_d + (1.0 - ndot) * 2.0;
				if (score < best_fallback_plane) {
					best_fallback_plane = score;
					best_fallback_coord = ap_coord;
				}

				float w_plane = clamp(1.0 - plane_d / max_plane, 0.0, 1.0);
				w_plane *= w_plane;
				float w_norm = ndot * ndot;
				w_norm *= w_norm;
				uvec2 sp_px = texelFetch(usampler2D(probe_screen_pos, nearest_clamp), ap_coord, 0).xy;
				float dist_px = length(vec2(pix) - vec2(sp_px));
				float w_screen = 1.0 / (1.0 + dist_px / float(ts));
				float w = w_screen * w_plane * w_norm;
				if (w <= 1e-4) {
					continue;
				}
				irr_sum += vgi_sample_probe_irr(ap_coord, bent_n) * w;
				w_sum += w;
			}
		}
	}

	vec3 irr;
	if (w_sum > 1e-4) {
		irr = irr_sum / w_sum;
	} else if (best_fallback_coord.x >= 0) {
		irr = vgi_sample_probe_irr(best_fallback_coord, bent_n);
	} else {
		irr = mix(fp.sky_horizon_color, fp.sky_zenith_color, clamp(bent_n.y * 0.35 + 0.35, 0.0, 0.70));
	}

	irr *= mix(ao, 1.0, 0.15);

	vec3 indoor_probe = world_pos_m + world_n * 0.10;
	ivec3 cell_l0 = ivec3(floor((indoor_probe - fp.anchor_l0_m) / max(fp.cell_size_l0_m, 0.01)));
	if (all(greaterThanEqual(cell_l0, ivec3(0))) && all(lessThan(cell_l0, fp.dims_l0))) {
		ivec3 tc0 = vgi_logical_to_texel(cell_l0, fp, 0u);
		uint m0 = texelFetch(usampler3D(edge_mask_l0, nearest_clamp), tc0, 0).r;
		if ((m0 & VGI_CELL_INDOOR) != 0u) {
			float sky_luma = dot(0.5 * (fp.sky_zenith_color + fp.sky_horizon_color), vec3(0.2126, 0.7152, 0.0722));
			float eff_min_indoor = min(fp.min_indoor_ambient, max(0.0015, sky_luma * 0.22));
			irr = max(irr, vec3(eff_min_indoor));
		}
	}

	imageStore(gi_raw_out, pix, vec4(max(irr, vec3(0.0)), 1.0));
}

#endif
