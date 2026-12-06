#[vertex]

#version 450

#VERSION_DEFINES

layout(location = 0) out vec2 view_uv;

void main() {
	view_uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(view_uv * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#extension GL_KHR_shader_subgroup_arithmetic : enable
#extension GL_KHR_shader_subgroup_ballot : enable

#define MAX_VIEWS 2
#define M_PI 3.14159265359
#ifdef DEFERRED_OMNI_ONLY
#define DEFERRED_POINT_BRDF_ONLY
#define SHADOWS_DISABLED
#else
#define DEFERRED_CLUSTERED_LIGHTING
#endif
#define DIFFUSE_BURLEY
#define SPECULAR_SCHLICK_GGX

#include "../half_inc.glsl"
#include "../light_data_inc.glsl"
#include "../oct_inc.glsl"
#include "../scene_data_inc.glsl"
#include "scene_ssao_inc.glsl"

layout(location = 0) in vec2 view_uv;
layout(location = 0) out vec4 hdr_color;

#ifndef DEFERRED_OMNI_ONLY
layout(set = 0, binding = 2) uniform sampler shadow_sampler;
layout(set = 0, binding = 4, std430) restrict readonly buffer SpotBuffer {
	LightData data[];
}
spot_lights;
layout(set = 0, binding = 7, std140) uniform DirectionalBuffer {
	DirectionalLightData data[MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS];
}
directional_lights;
layout(set = 1, binding = 5) uniform texture2D shadow_atlas;
layout(set = 1, binding = 6) uniform texture2D directional_shadow_atlas;
layout(set = 1, binding = 37) uniform texture2DArray contact_shadow_layers;

// Shadow quality is renderer-wide. Constant loop bounds match the Forward+ kernel.
layout(constant_id = 8) const uint packed_shadow_samples = 0u;

layout(constant_id = 1) const bool directional_soft_shadows = false;
layout(constant_id = 2) const bool no_omni_lights = false;
layout(constant_id = 3) const bool no_spot_lights = false;
layout(constant_id = 4) const bool simple_omni_sources = false;
layout(constant_id = 5) const bool use_contact_shadows = false;
layout(constant_id = 6) const bool single_directional = false;

bool sc_use_light_soft_shadows() {
	// Each local light checks its own size before using the soft shadow path.
	return true;
}
bool sc_use_directional_soft_shadows() {
	return directional_soft_shadows;
}
uint sc_soft_shadow_samples() {
	return (packed_shadow_samples >> 8u) & 63u;
}
uint sc_penumbra_shadow_samples() {
	return (packed_shadow_samples >> 14u) & 63u;
}
uint sc_directional_soft_shadow_samples() {
	return (packed_shadow_samples >> 20u) & 63u;
}
uint sc_directional_penumbra_shadow_samples() {
	return (packed_shadow_samples >> 26u) & 63u;
}
#endif

layout(set = 0, binding = 3, std430) restrict readonly buffer OmniBuffer {
	LightData data[];
}
omni_lights;
layout(set = 0, binding = 6, std430) restrict readonly buffer ReflectionProbeData {
	ReflectionData data[];
}
reflections;
layout(set = 0, binding = 17) uniform texture2D dfg;
layout(set = 1, binding = 4) uniform texture2DArray reflection_atlas;
layout(set = 1, binding = 0, std140) uniform SceneBlock {
	SceneData data;
}
scene_data_block;

#define scene scene_data_block.data
layout(set = 1, binding = 1, std140) uniform ClusterLayout {
	uint cluster_shift;
	uint cluster_width;
	uint cluster_type_size;
	uint words_per_cluster;
	uint ss_effects_flags;
	float ssao_light_affect;
	float ssao_ao_affect;
	uint pad1;
};
layout(set = 1, binding = 9, std430) restrict readonly buffer ClusterBuffer {
	uint cluster_words[];
};
layout(set = 1, binding = 12) uniform sampler nearest_clamp;
layout(set = 1, binding = 13) uniform sampler linear_clamp;
layout(set = 1, binding = 14) uniform sampler reflection_probe_sampler;
layout(set = 1, binding = 27) uniform texture2D ao_buffer;
layout(set = 1, binding = 35) uniform texture2D ssr_buffer;
layout(set = 1, binding = 36) uniform texture2D ssr_mip_level_buffer;
layout(set = 2, binding = 0) uniform texture2D albedo_specular;
layout(set = 2, binding = 1) uniform texture2D surface_normal;
layout(set = 2, binding = 2) uniform texture2D surface_params;
layout(set = 2, binding = 3) uniform texture2D emission_mantissa;
layout(set = 2, binding = 4) uniform utexture2D instance_data;
layout(set = 2, binding = 5) uniform texture2D scene_depth;

#ifdef DEFERRED_ENVIRONMENT
#ifdef USE_RADIANCE_OCTMAP_ARRAY
layout(set = 2, binding = 6) uniform texture2DArray radiance_octmap;
#else
layout(set = 2, binding = 6) uniform texture2D radiance_octmap;
#endif
layout(set = 2, binding = 7) uniform sampler sky_sampler;
#define DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP sky_sampler
layout(constant_id = 7) const bool depth_fog = false;
bool sc_use_depth_fog() {
	return depth_fog;
}
#include "scene_environment_inc.glsl"

// A quad may straddle geometry and empty pixels (or a forward exception).
// Derivatives across that boundary are unrelated to the visible surface.
float deferred_sky_footprint(vec3 direction, vec2 same_coverage) {
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	return vec3_to_oct_lod(dFdx(direction) * same_coverage.x, dFdy(direction) * same_coverage.y, scene.radiance_pixel_size);
#else
	return 0.0;
#endif
}
#endif

layout(constant_id = 0) const bool single_omni = false;
layout(constant_id = 9) const bool use_reflection_probes = false;
layout(constant_id = 10) const bool single_reflection_probe = false;

#define SAMPLER_LINEAR_CLAMP linear_clamp
// The shader generator expands a shared include only once, including inside inactive branches.
#define REFLECTION_PROBE_SAMPLER reflection_probe_sampler
#define REFLECTION_MULTIPLIER 1.0
#include "../scene_reflection_probe_inc.glsl"
#undef REFLECTION_MULTIPLIER
#include "../scene_forward_lights_inc.glsl"
#define SAMPLER_NEAREST_CLAMP nearest_clamp
#define SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP reflection_probe_sampler
#include "scene_ssr_inc.glsl"

#ifdef DEFERRED_CLUSTERED_LIGHTING
float sample_deferred_directional_shadow(DirectionalLightData light, vec3 vertex, vec3 geo_normal) {
	if (light.shadow_opacity <= 0.001) {
		return 1.0;
	}
	float shadow = 1.0;
#define CASCADE_LIGHT light
#define CASCADE_SCENE scene_data_block.data
#include "../directional_shadow_cascades_inc.glsl"
#undef CASCADE_SCENE
#undef CASCADE_LIGHT
	shadow = mix(shadow, 1.0, smoothstep(light.fade_from, light.fade_to, vertex.z));
	if (use_contact_shadows && light.sscs_index != 0xffffffffu) {
		float contact = textureLod(sampler2DArray(contact_shadow_layers, SAMPLER_LINEAR_CLAMP), vec3(view_uv, float(light.sscs_index)), 0.0).r;
		shadow = min(shadow, contact);
	}
	// Forward+ quantizes the cascade result before applying light opacity.
	shadow = float(uint(clamp(shadow * 255.0, 0.0, 255.0))) / 255.0;
	return mix(1.0, shadow, light.shadow_opacity);
}
#endif // DEFERRED_CLUSTERED_LIGHTING

void accumulate_omni(uint index, vec3 position, vec3 normal, vec3 view, vec3 f0, float roughness, float metallic,
		vec3 albedo, vec3 energy, inout vec3 diffuse, inout vec3 specular) {
	float alpha = 1.0;
#ifndef DEFERRED_OMNI_ONLY
	if (!simple_omni_sources) {
		light_process_omni(index, position, view, normal, vec3(0.0), vec3(0.0), f0, roughness, metallic, scene.taa_frame_count,
				albedo, alpha, view_uv, energy, diffuse, specular);
		return;
	}
#endif
	vec3 delta = omni_lights.data[index].position - position;
	float distance_to_light = length(delta);
	float falloff = get_omni_attenuation(distance_to_light, omni_lights.data[index].inv_radius, omni_lights.data[index].attenuation);
	light_compute(normal, delta / distance_to_light, view, 0.0, omni_lights.data[index].color, false, falloff,
			f0, roughness, metallic, omni_lights.data[index].specular_amount, albedo, alpha, view_uv, energy, diffuse, specular);
}

#ifndef DEFERRED_OMNI_ONLY
void accumulate_directional(uint layers, vec3 position, vec3 normal, vec3 geo_normal, vec3 view, vec3 f0,
		float roughness, float metallic, vec3 albedo, vec3 energy, inout vec3 diffuse, inout vec3 specular) {
	uint count = single_directional ? 1u : scene.directional_light_count;
	for (uint i = 0u; i < count; ++i) {
		DirectionalLightData light = directional_lights.data[i];
		if ((light.mask & layers) == 0u) {
			continue;
		}
		float shadow = sample_deferred_directional_shadow(light, position, geo_normal);
		float size = sc_use_directional_soft_shadows() ? light.size : 0.0;
		float alpha = 1.0;
		light_compute(normal, light.direction, view, size, light.color * light.energy, true, shadow,
				f0, roughness, metallic, light.specular, albedo, alpha, view_uv, energy, diffuse, specular);
	}
}
#endif

void accumulate_cluster(uint offset, uint slice, bool spot, uint layers, vec3 position, vec3 normal, vec3 view,
		vec3 f0, float roughness, float metallic, vec3 albedo, vec3 energy, inout vec3 diffuse, inout vec3 specular) {
	uint bounds = cluster_words[offset + words_per_cluster + slice];
	uint first = bounds & 65535u;
	uint end = bounds >> 16u;
	uint from_word = subgroupBroadcastFirst(subgroupMin(first >> 5u));
	uint to_word = subgroupBroadcastFirst(subgroupMax((end + 31u) >> 5u));
	for (uint i = from_word; i < to_word; ++i) {
		int word_start = int(i) * 32;
		int local_min = clamp(int(first) - word_start, 0, 32);
		int local_end = clamp(int(end) - word_start, 0, 32);
		uint mask = 0u;
		if (local_end > local_min) {
			mask = cluster_words[offset + i] & bitfieldInsert(0u, 0xffffffffu, local_min, local_end - local_min);
		}
		uint merged = subgroupBroadcastFirst(subgroupOr(mask));
		while (merged != 0u) {
			uint bit = uint(findMSB(merged));
			uint flag = 1u << bit;
			merged &= ~flag;
			if ((mask & flag) == 0u) {
				continue;
			}
			uint index = i * 32u + bit;
#ifndef DEFERRED_OMNI_ONLY
			if (spot) {
				if ((spot_lights.data[index].mask & layers) != 0u) {
					float alpha = 1.0;
					light_process_spot(index, position, view, normal, vec3(0.0), vec3(0.0), f0, roughness, metallic,
							scene.taa_frame_count, albedo, alpha, view_uv, energy, diffuse, specular);
				}
				continue;
			}
#endif
			if ((omni_lights.data[index].mask & layers) != 0u) {
				accumulate_omni(index, position, normal, view, f0, roughness, metallic, albedo, energy, diffuse, specular);
			}
		}
	}
}

void accumulate_reflection_probes(uint offset, uint slice, uint layers, vec3 position, vec3 view, vec3 normal, float roughness,
		inout vec3 ambient, inout vec3 reflection) {
	if (single_reflection_probe && (reflections.data[0].mask & layers) == 0u) {
		return;
	}
	hvec4 ambient_accum = hvec4(0.0);
	hvec4 reflection_accum = hvec4(0.0);
	// Probe parallax starts from the Forward+ reflection direction, before sky-specific transforms.
	vec3 direction = mix(normalize(reflect(-view, normal)), normal, roughness * roughness * roughness * roughness);

	if (single_reflection_probe) {
		// A single baked probe has index zero. The shared evaluator still checks its box.
		reflection_process(0u, position, hvec3(direction), hvec3(normal), half(roughness), hvec3(ambient),
				ambient_accum, reflection_accum);
	} else {
		uint bounds = cluster_words[offset + words_per_cluster + slice];
		uint first = bounds & 65535u;
		uint end = bounds >> 16u;
		for (uint word = first >> 5u; word < ((end + 31u) >> 5u); ++word) {
			uint word_start = word * 32u;
			uint local_first = max(first, word_start) - word_start;
			uint local_end = min(end, word_start + 32u) - word_start;
			if (local_first >= local_end) {
				continue;
			}
			uint mask = cluster_words[offset + word] & bitfieldInsert(0u, 0xffffffffu, int(local_first), int(local_end - local_first));
			while (mask != 0u && (ambient_accum.a < half(1.0) || reflection_accum.a < half(1.0))) {
				uint bit = uint(findMSB(mask));
				mask &= ~(1u << bit);
				uint index = word_start + bit;
				if ((reflections.data[index].mask & layers) != 0u) {
					reflection_process(index, position, hvec3(direction), hvec3(normal), half(roughness), hvec3(ambient),
							ambient_accum, reflection_accum);
				}
			}
		}
	}
	if (ambient_accum.a > half(0.0)) {
		ambient = ambient * max(1.0 - float(ambient_accum.a), 0.0) + vec3(ambient_accum.rgb);
	}
	if (reflection_accum.a > half(0.0)) {
		reflection = reflection * max(1.0 - float(reflection_accum.a), 0.0) + vec3(reflection_accum.rgb);
	}
}

void main() {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	uvec2 instance = texelFetch(usampler2D(instance_data, nearest_clamp), pixel, 0).rg;
	uint model = instance.y & 255u;
#if !defined(DEFERRED_ENVIRONMENT) || !defined(USE_RADIANCE_OCTMAP_ARRAY)
	if (model != 1u) {
		if (model == 0u) {
			discard;
		}
		hdr_color = texelFetch(sampler2D(albedo_specular, nearest_clamp), pixel, 0);
		return;
	}
#endif
	vec4 base = texelFetch(sampler2D(albedo_specular, nearest_clamp), pixel, 0);
	vec4 surface = texelFetch(sampler2D(surface_params, nearest_clamp), pixel, 0);
	vec4 emission = texelFetch(sampler2D(emission_mantissa, nearest_clamp), pixel, 0);
	vec3 normal = oct_to_vec3(texelFetch(sampler2D(surface_normal, nearest_clamp), pixel, 0).rg);
	float depth = texelFetch(sampler2D(scene_depth, nearest_clamp), pixel, 0).r;
	vec4 projected = scene.inv_projection_matrix * vec4(view_uv * 2.0 - 1.0, depth, 1.0);
	vec3 position = projected.xyz / projected.w;
	vec3 view = -normalize(position);
	uint roughness_low = uint(round(surface.r * 65535.0));
	uint roughness_high = (packHalf2x16(vec2(emission.a, 0.0)) & 0xffffu) - 0x0400u;
	float roughness = uintBitsToFloat((roughness_high << 16u) | roughness_low);
	float metallic = surface.g;
	float ao = surface.b;
#ifdef DEFERRED_ENVIRONMENT
	vec2 same_coverage = vec2(1.0);
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	if (model != 1u) {
		// Uncovered MRT channels may be uninitialized.
		position = vec3(0.0, 0.0, -1.0);
		view = vec3(0.0, 0.0, 1.0);
		normal = view;
		roughness = 1.0;
	}
	float covered = float(model == 1u);
	same_coverage = vec2(1.0) - abs(vec2(dFdx(covered), dFdy(covered)));
#endif
	vec3 reflect_dir = mix(reflect(-view, normal), normal, roughness * roughness);
	float horizon = min(1.0 + dot(reflect_dir, normal), 1.0);
	reflect_dir = scene.radiance_inverse_xform * reflect_dir;
	vec3 ambient_dir = scene.radiance_inverse_xform * normal;
	float reflection_lod = deferred_sky_footprint(reflect_dir, same_coverage);
	float ambient_lod = deferred_sky_footprint(ambient_dir, same_coverage);
	float fog_lod = deferred_sky_footprint(scene.radiance_inverse_xform * position, same_coverage);
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	if (model == 0u) {
		discard;
	}
	if (model == 2u) {
		hdr_color = base;
		return;
	}
#endif
#endif

	float ao_light_affect = surface.a;
	if (bool(ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO)) {
		vec2 screen_uv = gl_FragCoord.xy * scene.screen_pixel_size;
		float screen_ao = textureLod(sampler2D(ao_buffer, linear_clamp), screen_uv, 0.0).r;
		apply_screen_space_ao(screen_ao, ssao_light_affect, ssao_ao_affect, ao, ao_light_affect);
	}
	vec3 f0 = F0(metallic, base.a, base.rgb);
	float ndotv = clamp(dot(normal, view), 0.0001, 1.0);
	vec2 env_brdf = textureLod(sampler2D(dfg, linear_clamp), vec2(ndotv, 1.0 - roughness), 0.0).rg;
	vec3 energy = 1.0 + f0 * (1.0 / env_brdf.y - 1.0);
	vec3 ambient = bool(scene.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT) ? scene.ambient_light_color_energy.rgb : vec3(0.0);
	vec3 reflection = bool(scene.flags & SCENE_DATA_FLAGS_USE_REFLECTION_COLOR) ? scene.reflection_color.rgb : vec3(0.0);
#ifdef DEFERRED_ENVIRONMENT
	if (bool(scene.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT) && bool(scene.flags & SCENE_DATA_FLAGS_USE_AMBIENT_CUBEMAP)) {
		vec3 sky_ambient = sample_scene_sky(ambient_dir, MAX_ROUGHNESS_LOD, ambient_lod, false) * scene.IBL_exposure_normalization;
		ambient = mix(ambient, sky_ambient * scene.ambient_light_color_energy.a, scene.ambient_color_sky_mix);
	}
	if (bool(scene.flags & SCENE_DATA_FLAGS_USE_REFLECTION_CUBEMAP)) {
		reflection = sample_scene_sky(reflect_dir, sqrt(roughness) * MAX_ROUGHNESS_LOD, reflection_lod, true);
		reflection *= scene.IBL_exposure_normalization * horizon * horizon * scene.ambient_light_color_energy.a;
	}
#endif
	uvec2 tile = uvec2(pixel) >> cluster_shift;
	uint offset = (cluster_width * tile.y + tile.x) * (words_per_cluster + 32u);
	uint slice = uint(clamp((-position.z / scene.z_far) * 32.0, 0.0, 31.0));
	if (use_reflection_probes) {
		accumulate_reflection_probes(offset + cluster_type_size * 4u, slice, instance.x, position, view, normal, roughness, ambient, reflection);
	}
#ifdef MULTI_BOUNCE_OCCLUSION_ENABLED
	vec3 a = 2.0404 * base.rgb - vec3(0.3324);
	vec3 b = -4.7951 * base.rgb + vec3(0.6417);
	vec3 c = 2.7552 * base.rgb + vec3(0.6903);
	ambient *= max(vec3(ao), ((ao * a + b) * ao + c) * ao);
#else
	ambient *= ao;
#endif
#ifndef SPECULAR_OCCLUSION_DISABLED
	float occlusion = min(dot(ambient, vec3(0.3, 0.59, 0.11)) * 8.0, 1.0);
	reflection *= max(min((1.0 - roughness) * metallic * occlusion * 10.0, 1.0), occlusion);
#endif
	reflection = apply_screen_space_reflections(gl_FragCoord.xy * scene.screen_pixel_size, roughness, ss_effects_flags, reflection);
	float f90 = clamp(50.0 * f0.g, metallic, 1.0);
	reflection *= energy * ((f90 - f0) * env_brdf.x + f0 * env_brdf.y);

	vec3 diffuse = vec3(0.0);
	vec3 specular = vec3(0.0);
#ifndef DEFERRED_OMNI_ONLY
	if (single_directional || scene.directional_light_count != 0u) {
		uvec2 oct_bits = uvec2((instance.y >> 8u) & 4095u, instance.y >> 20u);
		vec3 geo_normal = oct_to_vec3(vec2(oct_bits) * (2.0 / 4095.0) - 1.0);
		accumulate_directional(instance.x, position, normal, geo_normal, view, f0, roughness, metallic, base.rgb, energy, diffuse, specular);
	}
#endif
	// With exactly one plain Omni, the shared attenuation gives its analytic range.
	if (single_omni) {
		if ((omni_lights.data[0].mask & instance.x) != 0u) {
			accumulate_omni(0u, position, normal, view, f0, roughness, metallic, base.rgb, energy, diffuse, specular);
		}
	}
	{
#ifdef DEFERRED_OMNI_ONLY
		if (!single_omni) {
#else
		if (!single_omni && !no_omni_lights) {
#endif
			accumulate_cluster(offset, slice, false, instance.x, position, normal, view, f0, roughness, metallic, base.rgb, energy, diffuse, specular);
		}
#ifndef DEFERRED_OMNI_ONLY
		if (!no_spot_lights) {
			accumulate_cluster(offset + cluster_type_size, slice, true, instance.x, position, normal, view, f0, roughness, metallic, base.rgb, energy, diffuse, specular);
		}
#endif
	}
	float direct_ao = mix(1.0, ao, ao_light_affect);
	ambient *= base.rgb;
	diffuse *= base.rgb;
	diffuse *= direct_ao;
	specular *= direct_ao;
	diffuse *= 1.0 - metallic;
	ambient *= 1.0 - metallic;
	hdr_color = vec4(emission.rgb + ambient + diffuse + specular + reflection, scene.pass_alpha_multiplier);
#ifdef DEFERRED_ENVIRONMENT
	if (bool(scene.flags & SCENE_DATA_FLAGS_USE_FOG)) {
		vec4 fog = scene_environment_fog(position, fog_lod);
		// Match the material pass's half-precision premultiplied inscatter/transmittance.
		fog = vec4(fog.rgb * fog.a, 1.0 - fog.a);
		fog = vec4(unpackHalf2x16(packHalf2x16(fog.rg)), unpackHalf2x16(packHalf2x16(fog.ba)));
		hdr_color.rgb = hdr_color.rgb * fog.a + fog.rgb;
	}
#endif
}
