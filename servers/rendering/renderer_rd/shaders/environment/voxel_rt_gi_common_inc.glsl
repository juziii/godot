// Shared definitions and helpers for VoxelRTGI compute passes.
// World coordinates are Godot Y-up in metres.

#ifndef VOXEL_RT_GI_COMMON_INC_GLSL
#define VOXEL_RT_GI_COMMON_INC_GLSL

#define VGI_EDGE_NEG_X (1u << 0)
#define VGI_EDGE_POS_X (1u << 1)
#define VGI_EDGE_NEG_Z (1u << 2)
#define VGI_EDGE_POS_Z (1u << 3)
#define VGI_EDGE_NEG_Y (1u << 4)
#define VGI_EDGE_POS_Y (1u << 5)
#define VGI_CELL_SOLID (1u << 6)
#define VGI_CELL_INDOOR (1u << 7)
#define VGI_SPLIT_SHIFT 8u
#define VGI_SPLIT_MASK (3u << VGI_SPLIT_SHIFT)
#define VGI_SPLIT_NONE 0u
#define VGI_SPLIT_DIAG_UP 1u
#define VGI_SPLIT_DIAG_DOWN 2u
#define VGI_SPLIT_TRI_FLOOR 3u
#define VGI_DIAG_BLOCKED (1u << 10)
#define VGI_CELL_VALID (1u << 12)

#define VGI_PI 3.14159265359

struct FVoxelRtGiFrameParams {
	vec3 anchor_l0_m;
	float cell_size_l0_m;

	ivec3 dims_l0;
	uint active_count;

	vec3 anchor_l1_m;
	float cell_size_l1_m;

	ivec3 dims_l1;
	uint split_pool_capacity;

	vec3 sun_dir;
	float sun_irradiance_scale;

	vec3 sun_color;
	uint frame_counter;

	vec3 sky_zenith_color;
	float indirect_saturation_limit;

	vec3 sky_horizon_color;
	float min_indoor_ambient;

	vec3 fixed_debug_color;
	uint debug_mode;

	vec4 camera_world_pos_and_flags; // xyz = camera world pos (m), w = packed flags (uintBitsToFloat)

	mat4 view_to_world;
	mat4 inv_projection;
	mat4 world_to_view;
	mat4 projection;

	ivec2 screen_size;
	ivec2 half_size;

	uint light_count;
	uint max_shadowed_lights;
	uint staging_capacity;
	uint invalidation_count;

	vec3 light_grid_origin_m;
	float light_grid_cell_size_m;

	ivec3 light_grid_dims;
	uint inject_start_index;

	uint inject_count;
	uint skyvis_count;
	uint cluster_shift;
	uint cluster_width;

	uint cluster_type_size;
	uint max_cluster_element_div32;
	float z_near;
	float z_far;

	uint sun_bounce_ema_bits; // float ema in bits
	uint local_light_shadow_mask_bits;
	float water_reflection_intensity;
	float world_to_meters; // e.g. 0.01 when scene units are centimetres, 1.0 for metres.

	mat4 prev_world_to_view;
	mat4 prev_projection;
};

struct FVoxelRtGiLight {
	vec3 position_m;
	float radius_m;

	vec3 color; // linear RGB radiance * intensity
	float attenuation;

	vec3 direction;
	float cos_outer;

	float cone_scale;
	float emissive_core_radius_m;
	uint flags; // bit 0 = is_spot, bit 1 = casts_shadow
	uint shadow_slot; // 0..31 or 0xFFFFFFFFu
};

struct FVoxelRtGiInstanceMeta {
	uint material_offset;
	uint material_count;
	uint packed_albedo_flags; // rgb8 + flags
	uint pad0;
};

// Per-primitive compact record (8 bytes).
struct FVoxelRtGiPrimitive {
	uint albedo_flags; // bits 0..23: linear RGB8 front albedo, bit 24: double_sided, bit 25: translucent, bits 26..31: emissive_idx
	uint normal_back;  // bits 0..15: octahedral snorm8x2 local normal, bits 16..31: RGB565 back albedo (or unused)
};

struct FVoxelRtGiStagingEntry {
	uint packed_coord; // bit 0..9 x, 10..19 y, 20..29 z, 30 level, 31 is_split_b
	uint split_slot;
	uint skyvis_packed;
	uint pad0;
	vec4 sh_r;
	vec4 sh_g;
	vec4 sh_b;
};

struct FVoxelRtGiSplitEntry {
	vec4 sky_vis;
	vec4 sh_r;
	vec4 sh_g;
	vec4 sh_b;
};

struct FVoxelRtGiLightVisMeta {
	ivec3 box_min;
	uint word_offset;
	ivec3 box_dims;
	uint flags; // bit 0 = valid, bit 1 = is_spot
};

uint vgi_hash_u32(uint x) {
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	x = (x >> 16u) ^ x;
	return x;
}

float vgi_rand(inout uint state) {
	state = vgi_hash_u32(state);
	return float(state & 0x00FFFFFFu) / float(0x01000000u);
}

vec3 vgi_cosine_hemisphere(vec3 n, inout uint rng) {
	float u1 = vgi_rand(rng);
	float u2 = vgi_rand(rng);
	float r = sqrt(u1);
	float theta = 2.0 * VGI_PI * u2;
	vec3 tangent = abs(n.y) < 0.999 ? normalize(cross(vec3(0.0, 1.0, 0.0), n)) : normalize(cross(vec3(1.0, 0.0, 0.0), n));
	vec3 bitangent = cross(n, tangent);
	return normalize(tangent * (r * cos(theta)) + bitangent * (r * sin(theta)) + n * sqrt(max(0.0, 1.0 - u1)));
}

float vgi_ign(vec2 p, uint frame) {
	vec2 pf = p + vec2(5.588238, 13.719231) * float(frame & 63u);
	return fract(52.9829189 * fract(0.06711056 * pf.x + 0.00583715 * pf.y));
}

vec3 vgi_cosine_hemisphere_uv(vec3 n, float u1, float u2) {
	float r = sqrt(clamp(u1, 0.0, 1.0));
	float theta = 2.0 * VGI_PI * u2;
	vec3 tangent = abs(n.y) < 0.999 ? normalize(cross(vec3(0.0, 1.0, 0.0), n)) : normalize(cross(vec3(1.0, 0.0, 0.0), n));
	vec3 bitangent = cross(n, tangent);
	return normalize(tangent * (r * cos(theta)) + bitangent * (r * sin(theta)) + n * sqrt(max(0.0, 1.0 - clamp(u1, 0.0, 1.0))));
}

vec3 vgi_uniform_hemisphere(uint idx, uint total, float jitter) {
	const float golden_angle = VGI_PI * (3.0 - sqrt(5.0));
	float z = (float(idx) + 0.5) / float(total);
	float r = sqrt(max(0.0, 1.0 - z * z));
	float phi = float(idx) * golden_angle + jitter * 6.2831853;
	return vec3(r * cos(phi), z, r * sin(phi));
}

vec4 vgi_sh_basis(vec3 dir) {
	// L0 + L1 directional basis scaled so integral against cos(theta) is energy conserving.
	return vec4(0.28209479, 0.48860251 * dir.x, 0.48860251 * dir.y, 0.48860251 * dir.z);
}

vec3 vgi_eval_sh(vec4 sh_r, vec4 sh_g, vec4 sh_b, vec3 normal) {
	// Cosine-weighted average incoming radiance (Ramamoorthi irradiance divided by PI):
	// A0/PI = 0.28209479, A1/PI = (2/3)*0.48860251 = 0.32573501.
	vec4 basis = vec4(0.28209479, 0.32573501 * normal.x, 0.32573501 * normal.y, 0.32573501 * normal.z);
	return max(vec3(0.0), vec3(dot(sh_r, basis), dot(sh_g, basis), dot(sh_b, basis)));
}

vec3 vgi_unpack_rgb8(uint packed_val) {
	return vec3(
		float(packed_val & 0xFFu) / 255.0,
		float((packed_val >> 8u) & 0xFFu) / 255.0,
		float((packed_val >> 16u) & 0xFFu) / 255.0
	);
}

uint vgi_resolve_sub_part(vec3 local01, vec2 normal_xz, uint edge_mask) {
	uint mode = (edge_mask & VGI_SPLIT_MASK) >> VGI_SPLIT_SHIFT;
	if (mode == VGI_SPLIT_DIAG_UP) {
		// DiagonalUp connects (0,0)-(1,1) in XZ: LeftTop is (z - x > 0), RightBottom is (z - x < 0).
		float d = local01.z - local01.x;
		if (abs(d) < 0.04) {
			d = normal_xz.y - normal_xz.x;
		}
		return d >= 0.0 ? 0u : 1u;
	} else if (mode == VGI_SPLIT_DIAG_DOWN) {
		// DiagonalDown connects (0,1)-(1,0): LeftBottom is (x + z < 1), RightTop is (x + z > 1).
		float d = (local01.x + local01.z) - 1.0;
		if (abs(d) < 0.04) {
			d = normal_xz.x + normal_xz.y;
		}
		return d <= 0.0 ? 0u : 1u;
	}
	return 0u;
}

uint vgi_find_split_slot(ivec3 cell, uint level, uint capacity) {
	if (capacity == 0u) {
		return 0xFFFFFFFFu;
	}
	// Caller hashes cell + level into split_cell_lookup buffer.
	return 0xFFFFFFFFu;
}

vec3 vgi_clamp_saturation(vec3 color, float limit) {
	float lum = dot(color, vec3(0.2126, 0.7152, 0.0722));
	if (lum <= 1e-5) {
		return color;
	}
	vec3 chroma = color - vec3(lum);
	float max_c = max(abs(chroma.r), max(abs(chroma.g), abs(chroma.b)));
	float allowed = lum * limit;
	if (max_c > allowed && max_c > 1e-5) {
		color = vec3(lum) + chroma * (allowed / max_c);
	}
	return max(color, vec3(0.0));
}

bool vgi_step_axis_blocked(uint mask_from, uint mask_to, ivec3 step_dir) {
	if (step_dir.x > 0) return ((mask_from & VGI_EDGE_POS_X) != 0u) || ((mask_to & VGI_EDGE_NEG_X) != 0u);
	if (step_dir.x < 0) return ((mask_from & VGI_EDGE_NEG_X) != 0u) || ((mask_to & VGI_EDGE_POS_X) != 0u);
	if (step_dir.z > 0) return ((mask_from & VGI_EDGE_POS_Z) != 0u) || ((mask_to & VGI_EDGE_NEG_Z) != 0u);
	if (step_dir.z < 0) return ((mask_from & VGI_EDGE_NEG_Z) != 0u) || ((mask_to & VGI_EDGE_POS_Z) != 0u);
	if (step_dir.y > 0) return ((mask_from & VGI_EDGE_POS_Y) != 0u) || ((mask_to & VGI_EDGE_NEG_Y) != 0u);
	if (step_dir.y < 0) return ((mask_from & VGI_EDGE_NEG_Y) != 0u) || ((mask_to & VGI_EDGE_POS_Y) != 0u);
	return false;
}

ivec3 vgi_anchor_cell(FVoxelRtGiFrameParams fp, uint level) {
	vec3 anchor = level == 0u ? fp.anchor_l0_m : fp.anchor_l1_m;
	float cs = level == 0u ? fp.cell_size_l0_m : fp.cell_size_l1_m;
	return ivec3(round(anchor / max(cs, 0.01)));
}

ivec3 vgi_world_to_texel(ivec3 world_cell, ivec3 dims) {
	ivec3 m = world_cell % dims;
	return m + ivec3(lessThan(m, ivec3(0))) * dims;
}

ivec3 vgi_logical_to_texel(ivec3 logical_cell, FVoxelRtGiFrameParams fp, uint level) {
	ivec3 dims = level == 0u ? fp.dims_l0 : fp.dims_l1;
	ivec3 world_cell = vgi_anchor_cell(fp, level) + logical_cell;
	return vgi_world_to_texel(world_cell, dims);
}

vec3 vgi_oct_uv_to_dir(vec2 uv01) {
	vec2 f = uv01 * 2.0 - 1.0;
	vec3 n = vec3(f.x, 1.0 - abs(f.x) - abs(f.y), f.y);
	if (n.y < 0.0) {
		vec2 sign_xz = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.z >= 0.0 ? 1.0 : -1.0);
		n.xz = (1.0 - abs(n.zx)) * sign_xz;
	}
	return normalize(n);
}

vec2 vgi_dir_to_oct_uv(vec3 n) {
	float inv_l1 = 1.0 / max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
	vec2 p = n.xz * inv_l1;
	if (n.y < 0.0) {
		vec2 sign_xz = vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
		p = (1.0 - abs(p.yx)) * sign_xz;
	}
	return p * 0.5 + 0.5;
}

ivec2 vgi_tile_jitter(uint frame, uint tile_size) {
	const vec2 k_jitter[8] = vec2[8](
		vec2(0.125, 0.125),
		vec2(0.625, 0.625),
		vec2(0.375, 0.875),
		vec2(0.875, 0.375),
		vec2(0.250, 0.500),
		vec2(0.750, 0.000),
		vec2(0.000, 0.750),
		vec2(0.500, 0.250)
	);
	vec2 j = k_jitter[frame & 7u];
	return clamp(ivec2(floor(j * float(tile_size))), ivec2(0), ivec2(int(tile_size) - 1));
}

vec3 vgi_tonemap_reinhard(vec3 c) {
	float lum = max(dot(c, vec3(0.2126, 0.7152, 0.0722)), 0.0);
	return c / (1.0 + lum);
}

vec3 vgi_inv_tonemap_reinhard(vec3 c) {
	float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
	return c / max(1.0 - lum, 1e-4);
}

#endif // VOXEL_RT_GI_COMMON_INC_GLSL
