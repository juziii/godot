#[compute]

#version 460

#VERSION_DEFINES

#if defined(MODE_DEBUG_HIT)
#extension GL_EXT_ray_query : require
#endif

#include "voxel_rt_gi_common_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParamsBlock {
	FVoxelRtGiFrameParams fp;
};

#if defined(MODE_DEBUG_HIT)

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

#endif

#if !defined(MODE_DEBUG_HIT) && !defined(MODE_TEMPORAL_ACCUM) && !defined(MODE_ATROUS_DENOISE)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D normal_roughness_buffer;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(set = 0, binding = 4) uniform utexture3D edge_mask_l0;
layout(set = 0, binding = 5) uniform utexture3D edge_mask_l1;
layout(set = 0, binding = 6) uniform texture3D sky_vis_l0;
layout(set = 0, binding = 7) uniform texture3D sky_vis_l1;
layout(set = 0, binding = 8) uniform texture3D sh_r_l0;
layout(set = 0, binding = 9) uniform texture3D sh_g_l0;
layout(set = 0, binding = 10) uniform texture3D sh_b_l0;
layout(set = 0, binding = 11) uniform texture3D sh_r_l1;
layout(set = 0, binding = 12) uniform texture3D sh_g_l1;
layout(set = 0, binding = 13) uniform texture3D sh_b_l1;
layout(set = 0, binding = 14, std430) restrict readonly buffer SplitLookupBuffer {
	uvec2 split_lookup[];
};
layout(set = 0, binding = 15, std430) restrict readonly buffer SplitPoolBuffer {
	FVoxelRtGiSplitEntry split_pool[];
};

#include "voxel_rt_gi_sample_inc.glsl"

#endif

#ifdef MODE_DEBUG_HIT

layout(rgba16f, set = 0, binding = 5) uniform restrict writeonly image2D debug_out;

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}
	vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
	vec2 ndc = uv * 2.0 - 1.0;
	vec4 target_view = fp.inv_projection * vec4(ndc, 0.5, 1.0);
	vec3 view_dir = normalize(target_view.xyz / target_view.w);
	vec3 origin_m = (fp.view_to_world * vec4(0.0, 0.0, 0.0, 1.0)).xyz * fp.world_to_meters;
	vec3 dir_world = normalize(mat3(fp.view_to_world) * view_dir);

	bool has_tlas = (floatBitsToUint(fp.camera_world_pos_and_flags.w) & (1u << 3)) != 0u;
	if (!has_tlas) {
		imageStore(debug_out, pix, vec4(0.0));
		return;
	}

	FVoxelRtGiHit hit = vgi_trace_tlas(origin_m, dir_world, 0.05, 512.0, gl_RayFlagsOpaqueEXT);
	if (!hit.hit) {
		imageStore(debug_out, pix, vec4(0.05, 0.08, 0.15, 0.0));
	} else if (fp.debug_mode == 1u) {
		imageStore(debug_out, pix, vec4(hit.normal * 0.5 + 0.5, 1.0));
	} else {
		imageStore(debug_out, pix, vec4(hit.albedo, 1.0));
	}
}

#elif defined(MODE_TEMPORAL_ACCUM)

layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D gbuf_cur;
layout(set = 0, binding = 3) uniform texture2D gi_raw;
layout(set = 0, binding = 4) uniform texture2D gi_history_prev;
layout(set = 0, binding = 5) uniform texture2D gbuf_prev;
layout(set = 0, binding = 6) uniform sampler nearest_clamp;
layout(rgba16f, set = 0, binding = 7) uniform restrict writeonly image2D gi_history_out;

layout(push_constant, std430) uniform TemporalPush {
	uint has_history;
	uint pad0;
	uint pad1;
	uint pad2;
} push;

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec4 cur_gb = texelFetch(sampler2D(gbuf_cur, nearest_clamp), pix, 0);
	vec4 cur_raw = texelFetch(sampler2D(gi_raw, nearest_clamp), pix, 0);
	float cur_z = cur_gb.w;
	if (cur_z <= 0.0 || cur_raw.a < 0.5) {
		imageStore(gi_history_out, pix, vec4(0.0));
		return;
	}
	vec3 cur_n = cur_gb.xyz;

	if (push.has_history != 0u) {
		vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
		float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;
		if (depth > 0.0) {
			vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
			vec4 view_pos = fp.inv_projection * clip;
			view_pos.xyz /= max(view_pos.w, 1e-6);
			vec4 world_pos_scene = fp.view_to_world * vec4(view_pos.xyz, 1.0);

			vec4 prev_view_pos = fp.prev_world_to_view * world_pos_scene;
			if (prev_view_pos.z < -0.01) {
				vec4 prev_clip = fp.prev_projection * prev_view_pos;
				if (abs(prev_clip.w) > 1e-5) {
					vec2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5 + 0.5;
					float exp_z = -prev_view_pos.z * fp.world_to_meters;
					if (all(greaterThanEqual(prev_uv, vec2(0.0))) && all(lessThan(prev_uv, vec2(1.0)))) {
						vec2 prev_f = prev_uv * vec2(fp.half_size) - 0.5;
						ivec2 base_px = ivec2(floor(prev_f));
						vec2 frac = clamp(prev_f - vec2(base_px), vec2(0.0), vec2(1.0));

						vec3 prev_view_n = normalize(mat3(fp.prev_world_to_view) * cur_n);
						float plane_scale = max(abs(prev_view_n.z), 0.15);

						vec4 hist_sum = vec4(0.0);
						float w_hist = 0.0;
						const ivec2 offs[4] = ivec2[4](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));
						float bws[4] = float[4](
							(1.0 - frac.x) * (1.0 - frac.y),
							frac.x * (1.0 - frac.y),
							(1.0 - frac.x) * frac.y,
							frac.x * frac.y
						);
						for (int i = 0; i < 4; i++) {
							ivec2 tp = clamp(base_px + offs[i], ivec2(0), fp.half_size - ivec2(1));
							vec4 p_gb = texelFetch(sampler2D(gbuf_prev, nearest_clamp), tp, 0);
							if (p_gb.w <= 0.0) {
								continue;
							}
							if (abs(p_gb.w - exp_z) * plane_scale > max(exp_z * 0.035, 0.10)) {
								continue;
							}
							if (dot(cur_n, p_gb.xyz) < 0.85) {
								continue;
							}
							vec4 p_h = texelFetch(sampler2D(gi_history_prev, nearest_clamp), tp, 0);
							if (p_h.a <= 0.0) {
								continue;
							}
							hist_sum += p_h * bws[i];
							w_hist += bws[i];
						}
						if (w_hist > 1e-3) {
							vec4 hist = hist_sum / w_hist;
							float lum_cur = dot(cur_raw.rgb, vec3(0.2126, 0.7152, 0.0722));
							float lum_hist = dot(hist.rgb, vec3(0.2126, 0.7152, 0.0722));
							float rel_diff = abs(lum_cur - lum_hist) / max(max(lum_cur, lum_hist), 0.08);
							float fast_update = smoothstep(0.25, 0.75, rel_diff);
							float new_count = min(hist.a + 1.0, 16.0);
							float base_alpha = max(1.0 / new_count, 0.08);
							float alpha = mix(base_alpha, 0.40, fast_update);
							new_count = mix(new_count, 2.5, fast_update);
							vec3 accum_rgb = mix(hist.rgb, cur_raw.rgb, alpha);
							imageStore(gi_history_out, pix, vec4(accum_rgb, new_count));
							return;
						}
					}
				}
			}
		}
	}

	imageStore(gi_history_out, pix, vec4(cur_raw.rgb, 1.0));
}

#elif defined(MODE_ATROUS_DENOISE)

layout(set = 0, binding = 1) uniform texture2D gi_in;
layout(set = 0, binding = 2) uniform texture2D gbuf_cur;
layout(set = 0, binding = 3) uniform sampler nearest_clamp;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2D gi_out;

layout(push_constant, std430) uniform AtrousPush {
	uint step_size;
	uint is_final_pass;
	uint pad0;
	uint pad1;
} push;

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec4 c_gb = texelFetch(sampler2D(gbuf_cur, nearest_clamp), pix, 0);
	vec4 c_val = texelFetch(sampler2D(gi_in, nearest_clamp), pix, 0);
	if (c_gb.w <= 0.0 || c_val.a <= 0.0) {
		imageStore(gi_out, pix, vec4(0.0));
		return;
	}

	vec3 c_n = c_gb.xyz;
	float c_z = c_gb.w;
	vec3 c_view_n = normalize(mat3(fp.world_to_view) * c_n);
	float plane_scale = max(abs(c_view_n.z), 0.15);

	const float kernel[3] = float[3](1.0, 0.5, 0.25);
	int step_px = int(max(push.step_size, 1u));

	vec3 sum_tm = vec3(0.0);
	float sum_w = 0.0;

	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			ivec2 q = pix + ivec2(dx, dy) * step_px;
			if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, fp.half_size))) {
				continue;
			}
			vec4 q_gb = texelFetch(sampler2D(gbuf_cur, nearest_clamp), q, 0);
			vec4 q_val = texelFetch(sampler2D(gi_in, nearest_clamp), q, 0);
			if (q_gb.w <= 0.0 || q_val.a <= 0.0) {
				continue;
			}
			float kw = kernel[abs(dx)] * kernel[abs(dy)];
			float wn = pow(max(dot(c_n, q_gb.xyz), 0.0), 32.0);
			float dz = (abs(c_z - q_gb.w) * plane_scale) / max(c_z * 0.025 * float(step_px), 0.08);
			float wz = exp(-dz * dz);

			float w = kw * wn * wz;
			sum_tm += vgi_tonemap_reinhard(max(q_val.rgb, vec3(0.0))) * w;
			sum_w += w;
		}
	}

	vec3 filtered = sum_w > 1e-5 ? vgi_inv_tonemap_reinhard(sum_tm / sum_w) : c_val.rgb;
	if (push.is_final_pass != 0u) {
		filtered = vgi_clamp_saturation(max(filtered, vec3(0.0)), fp.indirect_saturation_limit);
		imageStore(gi_out, pix, vec4(filtered, 1.0));
	} else {
		imageStore(gi_out, pix, vec4(max(filtered, vec3(0.0)), c_val.a));
	}
}

#else // MODE_RESOLVE_AMBIENT

layout(rgba16f, set = 0, binding = 16) uniform restrict writeonly image2D ambient_out;

layout(push_constant, std430) uniform ResolvePush {
	uint split_lookup_mask;
	uint pad0;
	uint pad1;
	uint pad2;
} push;

vec3 vgi_decode_view_normal(vec4 nr) {
	float r = nr.w;
	if (r > 0.5) r = 1.0 - r;
	return normalize(nr.xyz * 2.0 - 1.0);
}

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
	float depth = textureLod(sampler2D(depth_buffer, nearest_clamp), uv, 0.0).r;
	if (depth <= 0.0) {
		imageStore(ambient_out, pix, vec4(0.0));
		return;
	}

	if (fp.debug_mode == 7u) {
		// Phase 0B fixed debug tint verification.
		imageStore(ambient_out, pix, vec4(fp.fixed_debug_color, 1.0));
		return;
	}

	vec4 clip = vec4(uv * 2.0 - 1.0, depth, 1.0);
	vec4 view_pos = fp.inv_projection * clip;
	view_pos.xyz /= max(view_pos.w, 1e-6);

	vec3 world_pos_m = (fp.view_to_world * vec4(view_pos.xyz, 1.0)).xyz * fp.world_to_meters;
	vec3 view_n = vgi_decode_view_normal(textureLod(sampler2D(normal_roughness_buffer, nearest_clamp), uv, 0.0));
	vec3 world_n = normalize(mat3(fp.view_to_world) * view_n);

	vec3 cam_pos_m = fp.camera_world_pos_and_flags.xyz * fp.world_to_meters;
	vec3 view_dir = normalize(cam_pos_m - world_pos_m);
	// Smart adaptive offset: prefer larger clearance so protruding cornices/trims don't sample solid cells,
	// falling back to close offset if stepping outward would cross into a separate thin-wall room.
	vec3 p_near = world_pos_m + world_n * 0.07;
	vec3 p_far = world_pos_m + world_n * 0.16 + view_dir * 0.05;
	ivec3 c_near = ivec3(floor((p_near - fp.anchor_l0_m) / max(fp.cell_size_l0_m, 0.01)));
	ivec3 c_far = ivec3(floor((p_far - fp.anchor_l0_m) / max(fp.cell_size_l0_m, 0.01)));
	vec3 sample_pos_m = p_far;
	if (all(greaterThanEqual(c_near, ivec3(0))) && all(lessThan(c_near, fp.dims_l0))) {
		uint m_near = vgi_fetch_edge_mask(c_near, 0u, fp);
		if ((m_near & VGI_CELL_SOLID) == 0u && c_far != c_near) {
			if (all(greaterThanEqual(c_far, ivec3(0))) && all(lessThan(c_far, fp.dims_l0))) {
				uint m_far = vgi_fetch_edge_mask(c_far, 0u, fp);
				ivec3 d_cell = c_far - c_near;
				if ((m_far & VGI_CELL_SOLID) != 0u || (abs(d_cell.x) + abs(d_cell.y) + abs(d_cell.z) == 1 && vgi_step_axis_blocked(m_near, m_far, d_cell))) {
					sample_pos_m = p_near;
				}
			}
		}
	}
	vec3 indirect;
	bool valid = vgi_try_sample_indirect_irradiance(sample_pos_m, world_n, fp, push.split_lookup_mask, indirect);

	if (fp.debug_mode == 2u) {
		ivec3 c = ivec3(floor((sample_pos_m - fp.anchor_l0_m) / fp.cell_size_l0_m));
		uint m = (all(greaterThanEqual(c, ivec3(0))) && all(lessThan(c, fp.dims_l0))) ? vgi_fetch_edge_mask(c, 0u, fp) : 0u;
		indirect = vec3(float((m & 0x0Fu) != 0u), float((m & VGI_CELL_INDOOR) != 0u), float((m & VGI_SPLIT_MASK) != 0u));
		valid = true;
	}

	imageStore(ambient_out, pix, vec4(indirect, valid ? 1.0 : 0.0));
}

#endif
