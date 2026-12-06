#define SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR (1 << 2)
#define SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR (1 << 3)

vec3 apply_screen_space_reflections(vec2 screen_uv, float roughness, uint effects_flags, vec3 indirect_specular) {
	if (!bool(effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR)) {
		return indirect_specular;
	}

	bool resolve_ssr = bool(effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR);
	float ssr_mip_level = 0.0;
	if (resolve_ssr) {
#ifdef USE_MULTIVIEW
		ssr_mip_level = textureLod(sampler2DArray(ssr_mip_level_buffer, SAMPLER_NEAREST_CLAMP), vec3(screen_uv, ViewIndex), 0.0).x;
#else
		ssr_mip_level = textureLod(sampler2D(ssr_mip_level_buffer, SAMPLER_NEAREST_CLAMP), screen_uv, 0.0).x;
#endif
		ssr_mip_level *= 14.0;
	}

#ifdef USE_MULTIVIEW
	vec4 ssr = textureLod(sampler2DArray(ssr_buffer, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(screen_uv, ViewIndex), ssr_mip_level);
#else
	vec4 ssr = textureLod(sampler2D(ssr_buffer, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), screen_uv, ssr_mip_level);
#endif

	if (resolve_ssr) {
		const vec3 rec709_luminance_weights = vec3(0.2126, 0.7152, 0.0722);
		ssr.rgb /= 1.0 - dot(ssr.rgb, rec709_luminance_weights);
	}

	// Fade out near the trace's roughness cutoff. The SSR color is premultiplied.
	ssr *= smoothstep(0.0, 1.0, 1.0 - clamp((roughness - 0.6) / (0.7 - 0.6), 0.0, 1.0));
	return indirect_specular * (1.0 - ssr.a) + ssr.rgb;
}
