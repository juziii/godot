#[compute]
#version 450

#VERSION_DEFINES

#ifdef MODE_UNPACK_INDICES_16
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#endif

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	vec4 aabb_pos_and_flags; // xyz = aabb.position, w = uintBitsToFloat(unpack_flags)
	vec4 aabb_size_and_pad;  // xyz = aabb.size, w = unused
	vec4 uv_scale;           // xy = uv1, zw = uv2
	uint pos_stride_words;
	uint norm_offset_words;
	uint norm_stride_words;
	uint attrib_stride_words;
	uint color_word_ofs;
	uint uv_word_ofs;
	uint uv2_word_ofs;
	uint dst_vertex_offset;
	uint count;
	uint dst_first_index;
	uint reserved0;
	uint reserved1;
} params;

#ifdef MODE_UNPACK_VERTICES

#define UNPACK_FLAG_COMPRESSED (1u << 0)
#define UNPACK_FLAG_HAS_NORMAL (1u << 1)
#define UNPACK_FLAG_HAS_TANGENT (1u << 2)
#define UNPACK_FLAG_HAS_COLOR (1u << 3)
#define UNPACK_FLAG_HAS_UV (1u << 4)
#define UNPACK_FLAG_HAS_UV2 (1u << 5)

#define M_PI 3.14159265358979323846

#include "../oct_inc.glsl"

layout(set = 0, binding = 0, std430) restrict readonly buffer SrcVertices {
	uint src_vb[];
};

layout(set = 0, binding = 1, std430) restrict readonly buffer SrcAttributes {
	uint src_ab[];
};

layout(set = 1, binding = 0, std430) restrict writeonly buffer DstPositions {
	float dst_pos[];
};

layout(set = 1, binding = 1, std430) restrict writeonly buffer DstNormTan {
	uvec2 dst_norm_tan[];
};

layout(set = 1, binding = 2, std430) restrict writeonly buffer DstColors {
	uint dst_color[];
};

layout(set = 1, binding = 3, std430) restrict writeonly buffer DstUV {
	vec2 dst_uv[];
};

layout(set = 1, binding = 4, std430) restrict writeonly buffer DstUV2 {
	vec2 dst_uv2[];
};

void axis_angle_to_tbn(vec3 axis, float angle, out vec3 tangent, out vec3 binormal, out vec3 normal) {
	float c = cos(angle);
	float s = sin(angle);
	vec3 omc_axis = (1.0 - c) * axis;
	vec3 s_axis = s * axis;
	tangent = omc_axis.xxx * axis + vec3(c, -s_axis.z, s_axis.y);
	binormal = omc_axis.yyy * axis + vec3(s_axis.z, c, -s_axis.x);
	normal = omc_axis.zzz * axis + vec3(-s_axis.y, s_axis.x, c);
}

uint encode_uncompressed_tangent(vec3 tangent, float binormal_sign) {
	vec3 t = length(tangent) > 1e-6 ? normalize(tangent) : vec3(1.0, 0.0, 0.0);
	vec2 res = vec3_to_oct(t);
	float bias = 1.0 / 32767.0;
	res.y = max(res.y, bias);
	res.y = res.y * 0.5 + 0.5;
	res.y = (binormal_sign >= 0.0) ? res.y : (1.0 - res.y);
	uint packed_zw = packUnorm2x16(clamp(res, vec2(0.0), vec2(1.0)));
	// (0, 65535) triggers compressed format detection in scene_forward_clustered.glsl.
	if ((packed_zw & 0xFFFFu) == 0u && (packed_zw >> 16) == 65535u) {
		packed_zw = (65535u << 16) | 65535u;
	}
	return packed_zw;
}

vec3 build_ortho_tangent(vec3 normal) {
	vec3 up = abs(normal.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
	return normalize(cross(up, normal));
}

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= params.count) {
		return;
	}

	uint flags = floatBitsToUint(params.aabb_pos_and_flags.w);
	bool compressed = (flags & UNPACK_FLAG_COMPRESSED) != 0u;
	bool has_normal = (flags & UNPACK_FLAG_HAS_NORMAL) != 0u;
	bool has_tangent = (flags & UNPACK_FLAG_HAS_TANGENT) != 0u;
	bool has_color = (flags & UNPACK_FLAG_HAS_COLOR) != 0u;
	bool has_uv = (flags & UNPACK_FLAG_HAS_UV) != 0u;
	bool has_uv2 = (flags & UNPACK_FLAG_HAS_UV2) != 0u;

	uint dst_v = params.dst_vertex_offset + i;

	vec3 pos;
	vec3 nrm = vec3(0.0, 1.0, 0.0);
	vec3 tan_v = vec3(1.0, 0.0, 0.0);
	float bsign = 1.0;

	if (compressed) {
		uint vb_ofs = i * params.pos_stride_words;
		uint w0 = src_vb[vb_ofs + 0u];
		uint w1 = src_vb[vb_ofs + 1u];
		vec3 norm_p = vec3(
				float(w0 & 0xFFFFu),
				float(w0 >> 16),
				float(w1 & 0xFFFFu)) / 65535.0;
		pos = norm_p * params.aabb_size_and_pad.xyz + params.aabb_pos_and_flags.xyz;

		if (has_normal) {
			uint n_packed = src_vb[params.norm_offset_words + i * params.norm_stride_words];
			vec2 axis_oct = vec2(float(n_packed & 0xFFFFu), float(n_packed >> 16)) / 65535.0 * 2.0 - 1.0;
			vec3 axis = oct_to_vec3(axis_oct);
			float angle_raw = float(w1 >> 16) / 65535.0;
			bsign = angle_raw > 0.5 ? 1.0 : -1.0;
			float angle = abs(angle_raw * 2.0 - 1.0) * M_PI;
			vec3 binorm_dummy;
			axis_angle_to_tbn(axis, angle, tan_v, binorm_dummy, nrm);
			if (!has_tangent) {
				tan_v = build_ortho_tangent(nrm);
				bsign = 1.0;
			}
		}

		uint norm_xy = packUnorm2x16(clamp(vec3_to_oct(nrm), vec2(0.0), vec2(1.0)));
		uint tan_zw = encode_uncompressed_tangent(tan_v, bsign);
		dst_norm_tan[dst_v] = uvec2(norm_xy, tan_zw);
	} else {
		uint vb_ofs = i * params.pos_stride_words;
		pos = vec3(
				uintBitsToFloat(src_vb[vb_ofs + 0u]),
				uintBitsToFloat(src_vb[vb_ofs + 1u]),
				uintBitsToFloat(src_vb[vb_ofs + 2u]));

		uint norm_xy;
		uint tan_zw;
		if (has_normal) {
			uint nb = params.norm_offset_words + i * params.norm_stride_words;
			norm_xy = src_vb[nb + 0u];
			if (has_tangent && params.norm_stride_words >= 2u) {
				tan_zw = src_vb[nb + 1u];
				if ((tan_zw & 0xFFFFu) == 0u && (tan_zw >> 16) == 65535u) {
					tan_zw = (65535u << 16) | 65535u;
				}
			} else {
				vec2 n_oct = vec2(float(norm_xy & 0xFFFFu), float(norm_xy >> 16)) / 65535.0 * 2.0 - 1.0;
				nrm = oct_to_vec3(n_oct);
				tan_zw = encode_uncompressed_tangent(build_ortho_tangent(nrm), 1.0);
			}
		} else {
			norm_xy = packUnorm2x16(clamp(vec3_to_oct(nrm), vec2(0.0), vec2(1.0)));
			tan_zw = encode_uncompressed_tangent(tan_v, 1.0);
		}
		dst_norm_tan[dst_v] = uvec2(norm_xy, tan_zw);
	}

	dst_pos[dst_v * 3u + 0u] = pos.x;
	dst_pos[dst_v * 3u + 1u] = pos.y;
	dst_pos[dst_v * 3u + 2u] = pos.z;

	uint ab_base = i * params.attrib_stride_words;
	dst_color[dst_v] = has_color ? src_ab[ab_base + params.color_word_ofs] : 0xFFFFFFFFu;

	if (has_uv) {
		if (compressed) {
			uint uv_w = src_ab[ab_base + params.uv_word_ofs];
			vec2 uv = vec2(float(uv_w & 0xFFFFu), float(uv_w >> 16)) / 65535.0;
			if (params.uv_scale.xy != vec2(0.0)) {
				uv = (uv - 0.5) * params.uv_scale.xy;
			}
			dst_uv[dst_v] = uv;
		} else {
			uint wo = ab_base + params.uv_word_ofs;
			dst_uv[dst_v] = vec2(uintBitsToFloat(src_ab[wo + 0u]), uintBitsToFloat(src_ab[wo + 1u]));
		}
	} else {
		dst_uv[dst_v] = vec2(0.0);
	}

	if (has_uv2) {
		if (compressed) {
			uint uv_w = src_ab[ab_base + params.uv2_word_ofs];
			vec2 uv2 = vec2(float(uv_w & 0xFFFFu), float(uv_w >> 16)) / 65535.0;
			if (params.uv_scale.zw != vec2(0.0)) {
				uv2 = (uv2 - 0.5) * params.uv_scale.zw;
			}
			dst_uv2[dst_v] = uv2;
		} else {
			uint wo = ab_base + params.uv2_word_ofs;
			dst_uv2[dst_v] = vec2(uintBitsToFloat(src_ab[wo + 0u]), uintBitsToFloat(src_ab[wo + 1u]));
		}
	} else {
		dst_uv2[dst_v] = vec2(0.0);
	}
}

#else // Index modes

#ifdef MODE_UNPACK_INDICES_16
layout(set = 0, binding = 0, std430) restrict readonly buffer SrcIndices16 {
	uint16_t src_idx16[];
};
#elif defined(MODE_UNPACK_INDICES_32)
layout(set = 0, binding = 0, std430) restrict readonly buffer SrcIndices32 {
	uint src_idx32[];
};
#endif

layout(set = 0, binding = 1, std430) restrict writeonly buffer DstIndices {
	uint dst_indices[];
};

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= params.count) {
		return;
	}

#ifdef MODE_UNPACK_INDICES_16
	dst_indices[params.dst_first_index + i] = uint(src_idx16[i]);
#elif defined(MODE_UNPACK_INDICES_32)
	dst_indices[params.dst_first_index + i] = src_idx32[i];
#else
	dst_indices[params.dst_first_index + i] = i;
#endif
}

#endif
