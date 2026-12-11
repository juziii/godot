#[compute]
#version 450

#VERSION_DEFINES

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct GPUSceneInstancePatch {
	vec4 xform_row0;
	vec4 xform_row1;
	vec4 xform_row2;
	vec4 color;
	vec4 custom;
	vec4 world_sphere;
	uvec4 meta;  // x = handle, y = surface_group_id, z = bucket_id, w = layer_mask
	uvec4 state; // x = flags, y = reset_prev, z = reserved0, w = reserved1
};

struct GPUSceneInstanceGPU {
	vec4 xform_row0;
	vec4 xform_row1;
	vec4 xform_row2;
	vec4 prev_row0;
	vec4 prev_row1;
	vec4 prev_row2;
	vec4 color;
	vec4 custom;
	vec4 world_sphere;
	uvec4 ids; // x = surface_group_id, y = bucket_id, z = layer_mask, w = flags
};

layout(push_constant, std430) uniform Params {
	uint count;
	uint pad0;
	uint pad1;
	uint pad2;
} params;

#ifdef MODE_SCATTER_PATCHES
layout(set = 0, binding = 0, std430) restrict readonly buffer SrcPatches {
	GPUSceneInstancePatch patches[];
};
#else
layout(set = 0, binding = 0, std430) restrict readonly buffer HandleList {
	uint commit_handles[];
};
#endif

layout(set = 0, binding = 1, std430) restrict buffer DstInstances {
	GPUSceneInstanceGPU instances[];
};

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= params.count) {
		return;
	}

#ifdef MODE_SCATTER_PATCHES
	GPUSceneInstancePatch p = patches[i];
	uint h = p.meta.x;

	if (p.state.y != 0u) {
		instances[h].prev_row0 = p.xform_row0;
		instances[h].prev_row1 = p.xform_row1;
		instances[h].prev_row2 = p.xform_row2;
	} else {
		instances[h].prev_row0 = instances[h].xform_row0;
		instances[h].prev_row1 = instances[h].xform_row1;
		instances[h].prev_row2 = instances[h].xform_row2;
	}

	instances[h].xform_row0 = p.xform_row0;
	instances[h].xform_row1 = p.xform_row1;
	instances[h].xform_row2 = p.xform_row2;
	instances[h].color = p.color;
	instances[h].custom = p.custom;
	instances[h].world_sphere = p.world_sphere;
	instances[h].ids = uvec4(p.meta.y, p.meta.z, p.meta.w, p.state.x);
#else
	uint h = commit_handles[i];
	instances[h].prev_row0 = instances[h].xform_row0;
	instances[h].prev_row1 = instances[h].xform_row1;
	instances[h].prev_row2 = instances[h].xform_row2;
#endif
}
