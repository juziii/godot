#[compute]

#version 460

#VERSION_DEFINES

#extension GL_EXT_ray_query : require

#include "voxel_rt_gi_common_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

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

layout(set = 0, binding = 17, std430) restrict readonly buffer LocalLightBuffer {
	FVoxelRtGiLight local_lights[];
};

// Water prepass outputs from PASS_MODE_DEPTH_NORMAL_ROUGHNESS (half-res):
// water_surface_depth: Reversed-Z depth (0.0 = no water)
// water_surface_normal: View-space encoded normal + roughness (0,0,0,0 when cleared/empty)
layout(set = 0, binding = 18) uniform texture2D water_surface_depth;
layout(set = 0, binding = 19) uniform texture2D water_surface_normal;
layout(set = 0, binding = 20) uniform texture2D scene_color_tex;
layout(set = 0, binding = 21) uniform texture2D scene_depth_tex;
layout(set = 0, binding = 22) uniform sampler linear_clamp;
layout(set = 0, binding = 23) uniform sampler nearest_clamp;

layout(rgba16f, set = 0, binding = 24) uniform restrict writeonly image2D water_reflection_out;

layout(push_constant, std430) uniform WaterPush {
	uint split_lookup_mask;
	uint pad0;
	uint pad1;
	uint pad2;
} push;

#include "voxel_rt_gi_trace_inc.glsl"
#include "voxel_rt_gi_sample_inc.glsl"

float vgi_ray_sphere_intersect(vec3 origin, vec3 dir, vec3 center, float radius) {
	vec3 oc = origin - center;
	float b = dot(oc, dir);
	float c = dot(oc, oc) - radius * radius;
	float h = b * b - c;
	if (h < 0.0) return -1.0;
	float t = -b - sqrt(h);
	return t > 0.0 ? t : -1.0;
}

vec3 vgi_decode_view_normal(vec4 nr) {
	return normalize(nr.xyz * 2.0 - 1.0);
}

void main() {
	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pix, fp.half_size))) {
		return;
	}

	vec2 uv = (vec2(pix) + 0.5) / vec2(fp.half_size);
	float w_depth = textureLod(sampler2D(water_surface_depth, nearest_clamp), uv, 0.0).r;
	if (w_depth <= 0.0) {
		imageStore(water_reflection_out, pix, vec4(0.0));
		return;
	}

	float opaque_depth = textureLod(sampler2D(scene_depth_tex, nearest_clamp), uv, 0.0).r;
	// Reversed-Z: if opaque geometry is in front of water, skip reflection work.
	if (w_depth <= opaque_depth) {
		imageStore(water_reflection_out, pix, vec4(0.0));
		return;
	}

	vec4 w_nr = textureLod(sampler2D(water_surface_normal, nearest_clamp), uv, 0.0);
	if (dot(w_nr.xyz, w_nr.xyz) < 1e-6) {
		imageStore(water_reflection_out, pix, vec4(0.0));
		return;
	}

	vec4 clip = vec4(uv * 2.0 - 1.0, w_depth, 1.0);
	vec4 view_pos = fp.inv_projection * clip;
	view_pos.xyz /= max(view_pos.w, 1e-6);

	vec3 world_pos_m = (fp.view_to_world * vec4(view_pos.xyz, 1.0)).xyz * fp.world_to_meters;
	vec3 cam_pos_m = fp.camera_world_pos_and_flags.xyz * fp.world_to_meters;
	vec3 view_dir = normalize(world_pos_m - cam_pos_m);
	vec3 view_n = vgi_decode_view_normal(w_nr);
	vec3 water_n = normalize(mat3(fp.view_to_world) * view_n);
	vec3 refl_dir = reflect(view_dir, water_n);
	if (refl_dir.y < 0.02) {
		refl_dir = normalize(vec3(refl_dir.x, 0.02, refl_dir.z));
	}

	// Short screen-space trace first for fine shoreline detail.
	vec3 screen_refl = vec3(0.0);
	float screen_alpha = 0.0;
	vec3 refl_view = normalize(mat3(fp.world_to_view) * refl_dir);
	float ssr_step_scene = 0.35 / max(fp.world_to_meters, 1e-4);
	for (int s = 1; s <= 12; s++) {
		vec3 p_v = view_pos.xyz + refl_view * (float(s) * ssr_step_scene);
		vec4 p_c = fp.projection * vec4(p_v, 1.0);
		if (p_c.w <= 0.0) break;
		vec3 p_ndc = p_c.xyz / p_c.w;
		vec2 p_uv = p_ndc.xy * 0.5 + 0.5;
		if (any(lessThan(p_uv, vec2(0.005))) || any(greaterThan(p_uv, vec2(0.995)))) break;
		float d_scene = textureLod(sampler2D(scene_depth_tex, nearest_clamp), p_uv, 0.0).r;
		if (d_scene > 0.0 && p_ndc.z < d_scene) {
			vec4 s_vp = fp.inv_projection * vec4(p_ndc.xy, d_scene, 1.0);
			s_vp.xyz /= max(s_vp.w, 1e-6);
			if (abs(p_v.z - s_vp.z) < 1.5 * ssr_step_scene) {
				screen_refl = textureLod(sampler2D(scene_color_tex, linear_clamp), p_uv, 0.0).rgb;
				float edge_fade = smoothstep(0.0, 0.06, min(min(p_uv.x, 1.0 - p_uv.x), min(p_uv.y, 1.0 - p_uv.y)));
				screen_alpha = edge_fade;
				break;
			}
		}
	}

	bool has_tlas = (floatBitsToUint(fp.camera_world_pos_and_flags.w) & (1u << 3)) != 0u;
	vec3 rt_refl = mix(fp.sky_horizon_color, fp.sky_zenith_color, clamp(refl_dir.y, 0.0, 1.0));
	float max_trace_t = 320.0;

	if (screen_alpha < 0.99 && has_tlas) {
		FVoxelRtGiHit hit = vgi_trace_tlas(world_pos_m + vec3(0.0, 0.06, 0.0), refl_dir, 0.05, max_trace_t, gl_RayFlagsOpaqueEXT);
		if (hit.hit) {
			max_trace_t = hit.t;
			if (!hit.double_sided && dot(hit.geo_normal, refl_dir) > 0.0) {
				rt_refl = vec3(0.0);
			} else {
				vec3 hit_n = dot(refl_dir, hit.normal) < 0.0 ? hit.normal : -hit.normal;
				vec3 e_direct = vec3(0.0);
				if (fp.sun_dir.y > 0.0 && fp.sun_irradiance_scale > 0.0) {
					float ndotl = max(0.0, dot(hit_n, fp.sun_dir));
					if (ndotl > 0.001 && vgi_trace_shadow(hit.pos_m + hit_n * 0.04, fp.sun_dir, 0.02, 96.0)) {
						e_direct += fp.sun_color * (ndotl * fp.sun_irradiance_scale);
					}
				}
				vec3 l_indirect = vgi_sample_indirect_irradiance(hit.pos_m + hit_n * 0.06, hit_n, fp, push.split_lookup_mask);
				rt_refl = hit.emissive + hit.albedo * (e_direct / VGI_PI + l_indirect);
			}
		}
	}

	// Emissive light cores (torches/campfires) along the unoccluded reflection segment.
	uint light_cap = min(fp.light_count, 64u);
	for (uint li = 0u; li < light_cap; li++) {
		FVoxelRtGiLight l = local_lights[li];
		if (l.emissive_core_radius_m <= 0.0) continue;
		float st = vgi_ray_sphere_intersect(world_pos_m, refl_dir, l.position_m, l.emissive_core_radius_m);
		if (st > 0.05 && st < max_trace_t) {
			rt_refl = max(rt_refl, l.color * 2.5);
			max_trace_t = st;
		}
	}

	vec3 final_refl = mix(rt_refl, screen_refl, screen_alpha) * fp.water_reflection_intensity;
	imageStore(water_reflection_out, pix, vec4(final_refl, 1.0));
}
