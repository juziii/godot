#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D source_depth;
layout(set = 0, binding = 1) uniform sampler2D source_normal_roughness;
layout(r32f, set = 0, binding = 2) uniform restrict writeonly image2D dest_depth;
layout(rgba8, set = 0, binding = 3) uniform restrict writeonly image2D dest_normal_roughness;

layout(push_constant, std430) uniform Params {
	ivec2 screen_size;
	ivec2 pad;
}
params;

void get_sample(ivec2 sample_pos, inout float depth, inout ivec2 winner_sample_pos) {
	float sample_depth = texelFetch(source_depth, sample_pos, 0).x;

	if (depth < sample_depth) {
		depth = sample_depth;
		winner_sample_pos = sample_pos;
	}
}

void main() {
	ivec2 pixel_pos = ivec2(gl_GlobalInvocationID.xy);

	if (any(greaterThanEqual(pixel_pos, params.screen_size))) {
		return;
	}

	int sample_step = params.pad.x > 1 ? params.pad.x : 2;
	int half_step = sample_step >> 1;
	ivec2 tex_size = textureSize(source_depth, 0);
	ivec2 sample_pos = min(pixel_pos * sample_step + ivec2(0, 0), tex_size - 1);
	float depth = texelFetch(source_depth, sample_pos, 0).x;

	get_sample(min(pixel_pos * sample_step + ivec2(half_step, 0), tex_size - 1), depth, sample_pos);
	get_sample(min(pixel_pos * sample_step + ivec2(0, half_step), tex_size - 1), depth, sample_pos);
	get_sample(min(pixel_pos * sample_step + ivec2(half_step, half_step), tex_size - 1), depth, sample_pos);

#ifdef MODE_ODD_WIDTH
	get_sample(min(pixel_pos * sample_step + ivec2(sample_step, 0), tex_size - 1), depth, sample_pos);
	get_sample(min(pixel_pos * sample_step + ivec2(sample_step, half_step), tex_size - 1), depth, sample_pos);
#endif

#ifdef MODE_ODD_HEIGHT
	get_sample(min(pixel_pos * sample_step + ivec2(0, sample_step), tex_size - 1), depth, sample_pos);
	get_sample(min(pixel_pos * sample_step + ivec2(half_step, sample_step), tex_size - 1), depth, sample_pos);
#endif

#if defined(MODE_ODD_WIDTH) && defined(MODE_ODD_HEIGHT)
	get_sample(min(pixel_pos * sample_step + ivec2(sample_step, sample_step), tex_size - 1), depth, sample_pos);
#endif

	imageStore(dest_depth, pixel_pos, vec4(depth, 0.0, 0.0, 0.0));
	imageStore(dest_normal_roughness, pixel_pos, texelFetch(source_normal_roughness, sample_pos, 0));
}
