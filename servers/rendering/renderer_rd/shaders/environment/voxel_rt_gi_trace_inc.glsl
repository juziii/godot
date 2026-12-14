// Shared rayQueryEXT tracing & voxel SH sampling helpers for VoxelRTGI shaders.
// Includer must enable #version 460 + #extension GL_EXT_ray_query, include
// voxel_rt_gi_common_inc.glsl, and declare tlas, instance_metas, primitives, emissive_palette.

#ifndef VOXEL_RT_GI_TRACE_INC_GLSL
#define VOXEL_RT_GI_TRACE_INC_GLSL

struct FVoxelRtGiHit {
	bool hit;
	float t;
	vec3 pos_m;
	vec3 normal;
	vec3 geo_normal;
	vec3 albedo;
	vec3 emissive;
	bool translucent;
	bool double_sided;
};

vec3 vgi_decode_oct_16(uint packed_oct) {
	int ix = int(packed_oct & 0xFFu);
	int iz = int((packed_oct >> 8u) & 0xFFu);
	if (ix >= 128) ix -= 256;
	if (iz >= 128) iz -= 256;
	vec2 f = vec2(float(ix), float(iz)) / 127.0;
	vec3 n = vec3(f.x, 1.0 - abs(f.x) - abs(f.y), f.y);
	if (n.y < 0.0) {
		vec2 sign_xz = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.z >= 0.0 ? 1.0 : -1.0);
		n.xz = (1.0 - abs(n.zx)) * sign_xz;
	}
	return normalize(n);
}

vec3 vgi_unpack_rgb565(uint c) {
	return vec3(
		float((c >> 11u) & 0x1Fu) / 31.0,
		float((c >> 5u) & 0x3Fu) / 63.0,
		float(c & 0x1Fu) / 31.0
	);
}

// Note: The includer must declare:
// - uniform accelerationStructureEXT tlas;
// - readonly buffer InstanceMetaBuffer { FVoxelRtGiInstanceMeta instance_metas[]; };
// - readonly buffer PrimitiveBuffer { FVoxelRtGiPrimitive primitives[]; };
// - readonly buffer EmissivePaletteBuffer { vec4 emissive_palette[]; };

FVoxelRtGiHit vgi_trace_tlas(vec3 origin_m, vec3 dir, float t_min, float t_max, uint ray_flags) {
	FVoxelRtGiHit res;
	res.hit = false;
	res.t = t_max;
	res.pos_m = origin_m + dir * t_max;
	res.normal = vec3(0.0, 1.0, 0.0);
	res.geo_normal = vec3(0.0, 1.0, 0.0);
	res.albedo = vec3(0.0);
	res.emissive = vec3(0.0);
	res.translucent = false;
	res.double_sided = false;

	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, tlas, ray_flags, 0xFFu, origin_m, t_min, dir, t_max);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
			rayQueryConfirmIntersectionEXT(rq);
		}
	}

	if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
		res.hit = true;
		res.t = rayQueryGetIntersectionTEXT(rq, true);
		res.pos_m = origin_m + dir * res.t;

		uint custom_idx = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
		int prim_id = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true);
		bool front_face = rayQueryGetIntersectionFrontFaceEXT(rq, true);
		mat4x3 obj_to_world = rayQueryGetIntersectionObjectToWorldEXT(rq, true);

		FVoxelRtGiInstanceMeta meta = instance_metas[custom_idx];
		uint p_idx = meta.material_offset + uint(prim_id);
		FVoxelRtGiPrimitive prim = primitives[p_idx];

		vec3 local_n = vgi_decode_oct_16(prim.normal_back & 0xFFFFu);
		// Transform normal using upper 3x3; works for rigid & uniform-scale proxies.
		vec3 world_n = normalize(mat3(obj_to_world) * local_n);
		res.geo_normal = world_n;

		bool double_sided = (prim.albedo_flags & (1u << 24)) != 0u;
		bool hit_back = dot(world_n, dir) > 0.0;
		res.double_sided = double_sided;
		res.translucent = (prim.albedo_flags & (1u << 25)) != 0u;
		res.normal = (double_sided && hit_back) ? -world_n : world_n;

		if (hit_back && double_sided && ((prim.normal_back >> 16u) != 0u)) {
			res.albedo = vgi_unpack_rgb565(prim.normal_back >> 16u);
		} else if ((meta.packed_albedo_flags & 0x00FFFFFFu) != 0u) {
			// Dynamic instance tint override (e.g., painted furniture/doors).
			res.albedo = vgi_unpack_rgb8(meta.packed_albedo_flags);
		} else {
			res.albedo = vgi_unpack_rgb8(prim.albedo_flags);
		}

		uint emissive_idx = (prim.albedo_flags >> 26u) & 0x3Fu;
		if (emissive_idx > 0u) {
			res.emissive = emissive_palette[emissive_idx].rgb;
		}
	}
	return res;
}

bool vgi_trace_shadow(vec3 origin_m, vec3 dir, float t_min, float t_max) {
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT | gl_RayFlagsSkipClosestHitShaderEXT, 0xFFu, origin_m, t_min, dir, t_max);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
			rayQueryConfirmIntersectionEXT(rq);
		}
	}
	return rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT;
}

#endif // VOXEL_RT_GI_TRACE_INC_GLSL
