// Shared by the Forward+ material pass and the deferred resolve. The array layout
// separates the roughness layer from the screen-space texture footprint.
float scene_sky_lod(vec3 direction) {
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	return vec3_to_oct_lod(dFdx(direction), dFdy(direction), scene_data_block.data.radiance_pixel_size);
#else
	return 0.0;
#endif
}

vec3 sample_scene_sky(vec3 direction, float layer, float footprint, bool interpolate_layers) {
	float border = scene_data_block.data.radiance_border_size;
	vec2 uv = vec3_to_oct_with_border(direction, vec2(border, 1.0 - 2.0 * border));
#ifdef USE_RADIANCE_OCTMAP_ARRAY
	float lower;
	float blend = modf(layer, lower);
	vec3 a = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(uv, lower), footprint).rgb;
	if (interpolate_layers) {
		vec3 b = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(uv, lower + 1.0), footprint).rgb;
		return mix(a, b, blend);
	}
	return a;
#else
	return textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), uv, layer).rgb;
#endif
}

vec4 scene_environment_fog(vec3 vertex, float sky_lod) {
	vec3 fog_color = scene_data_block.data.fog_light_color;

	if (scene_data_block.data.fog_aerial_perspective > 0.0) {
		vec3 cube_view = scene_data_block.data.radiance_inverse_xform * vertex;
		// Begin at the second layer when available, keeping even the sharpest fog blurred.
		float layer = mix(min(1.0, MAX_ROUGHNESS_LOD), MAX_ROUGHNESS_LOD, 1.0 - (abs(vertex.z) - scene_data_block.data.z_near) / (scene_data_block.data.z_far - scene_data_block.data.z_near));
		vec3 sky_fog_color = sample_scene_sky(cube_view, layer, sky_lod, true);
		fog_color = mix(fog_color, sky_fog_color, scene_data_block.data.fog_aerial_perspective);
	}

#ifndef DEFERRED_OMNI_ONLY
	if (scene_data_block.data.fog_sun_scatter > 0.001) {
		vec3 view = normalize(vertex);

		for (uint i = 0; i < scene_data_block.data.directional_light_count; i++) {
			vec3 light_color = directional_lights.data[i].color * directional_lights.data[i].energy;
			float light_amount = pow(max(dot(view, directional_lights.data[i].direction), 0.0), 8.0);
			fog_color += light_color * light_amount * scene_data_block.data.fog_sun_scatter;
		}
	}
#endif

	float fog_amount = 0.0;

	if (sc_use_depth_fog()) {
		float fog_z = smoothstep(scene_data_block.data.fog_depth_begin, scene_data_block.data.fog_depth_end, length(vertex));
		float fog_quad_amount = pow(fog_z, scene_data_block.data.fog_depth_curve) * scene_data_block.data.fog_density;
		fog_amount = fog_quad_amount;
	} else {
		fog_amount = 1 - exp(min(0.0, -length(vertex) * scene_data_block.data.fog_density));
	}

	if (abs(scene_data_block.data.fog_height_density) >= 0.0001) {
		mat4 inv_view_matrix = transpose(mat4(scene_data_block.data.inv_view_matrix[0],
				scene_data_block.data.inv_view_matrix[1],
				scene_data_block.data.inv_view_matrix[2],
				vec4(0.0, 0.0, 0.0, 1.0)));

		float y = (inv_view_matrix * vec4(vertex, 1.0)).y;

		float y_dist = y - scene_data_block.data.fog_height;

		float vfog_amount = 1.0 - exp(min(0.0, y_dist * scene_data_block.data.fog_height_density));

		fog_amount = max(vfog_amount, fog_amount);
	}

	return vec4(fog_color, fog_amount);
}
