// Shared lexical block. Keeping the light expression at the call site lets
// Forward+ index its UBO directly without copying the full light structure.
// Inputs: vertex, geo_normal, directional_shadow_atlas, CASCADE_LIGHT, CASCADE_SCENE.
// Output: shadow.
{
	float depth_z = -vertex.z;
	vec3 light_dir = CASCADE_LIGHT.direction;
	vec3 base_normal_bias = geo_normal * (1.0 - max(0.0, dot(light_dir, -geo_normal)));

#define BIAS_FUNC(m_var, m_idx) \
	m_var.xyz += light_dir * CASCADE_LIGHT.shadow_bias[m_idx]; \
	vec3 normal_bias = base_normal_bias * CASCADE_LIGHT.shadow_normal_bias[m_idx]; \
	normal_bias -= light_dir * dot(light_dir, normal_bias); \
	m_var.xyz += normal_bias;

	//version with soft shadows, more expensive
	if (sc_use_directional_soft_shadows() && CASCADE_LIGHT.softshadow_angle > 0) {
		uint blend_count = 0;
		const uint blend_max = CASCADE_LIGHT.blend_splits ? 2 : 1;

		if (depth_z < CASCADE_LIGHT.shadow_split_offsets.x) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 0)

			vec4 pssm_coord = (CASCADE_LIGHT.shadow_matrix1 * v);
			pssm_coord /= pssm_coord.w;

			float range_pos = dot(CASCADE_LIGHT.direction, v.xyz);
			float range_begin = CASCADE_LIGHT.shadow_range_begin.x;
			float test_radius = (range_pos - range_begin) * CASCADE_LIGHT.softshadow_angle;
			vec2 tex_scale = CASCADE_LIGHT.uv_scale1 * test_radius;
			shadow = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * CASCADE_LIGHT.soft_shadow_scale, CASCADE_SCENE.taa_frame_count);
			blend_count++;
		}

		if (blend_count < blend_max && depth_z < CASCADE_LIGHT.shadow_split_offsets.y) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 1)

			vec4 pssm_coord = (CASCADE_LIGHT.shadow_matrix2 * v);
			pssm_coord /= pssm_coord.w;

			float range_pos = dot(CASCADE_LIGHT.direction, v.xyz);
			float range_begin = CASCADE_LIGHT.shadow_range_begin.y;
			float test_radius = (range_pos - range_begin) * CASCADE_LIGHT.softshadow_angle;
			vec2 tex_scale = CASCADE_LIGHT.uv_scale2 * test_radius;
			float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * CASCADE_LIGHT.soft_shadow_scale, CASCADE_SCENE.taa_frame_count);

			if (blend_count == 0) {
				shadow = s;
			} else {
				//blend
				float blend = smoothstep(0.0, CASCADE_LIGHT.shadow_split_offsets.x, depth_z);
				shadow = mix(shadow, s, blend);
			}

			blend_count++;
		}

		if (blend_count < blend_max && depth_z < CASCADE_LIGHT.shadow_split_offsets.z) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 2)

			vec4 pssm_coord = (CASCADE_LIGHT.shadow_matrix3 * v);
			pssm_coord /= pssm_coord.w;

			float range_pos = dot(CASCADE_LIGHT.direction, v.xyz);
			float range_begin = CASCADE_LIGHT.shadow_range_begin.z;
			float test_radius = (range_pos - range_begin) * CASCADE_LIGHT.softshadow_angle;
			vec2 tex_scale = CASCADE_LIGHT.uv_scale3 * test_radius;
			float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * CASCADE_LIGHT.soft_shadow_scale, CASCADE_SCENE.taa_frame_count);

			if (blend_count == 0) {
				shadow = s;
			} else {
				//blend
				float blend = smoothstep(CASCADE_LIGHT.shadow_split_offsets.x, CASCADE_LIGHT.shadow_split_offsets.y, depth_z);
				shadow = mix(shadow, s, blend);
			}

			blend_count++;
		}

		if (blend_count < blend_max && depth_z < CASCADE_LIGHT.shadow_split_offsets.w) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 3)

			vec4 pssm_coord = (CASCADE_LIGHT.shadow_matrix4 * v);
			pssm_coord /= pssm_coord.w;

			float range_pos = dot(CASCADE_LIGHT.direction, v.xyz);
			float range_begin = CASCADE_LIGHT.shadow_range_begin.w;
			float test_radius = (range_pos - range_begin) * CASCADE_LIGHT.softshadow_angle;
			vec2 tex_scale = CASCADE_LIGHT.uv_scale4 * test_radius;
			float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * CASCADE_LIGHT.soft_shadow_scale, CASCADE_SCENE.taa_frame_count);

			if (blend_count == 0) {
				shadow = s;
			} else {
				//blend
				float blend = smoothstep(CASCADE_LIGHT.shadow_split_offsets.y, CASCADE_LIGHT.shadow_split_offsets.z, depth_z);
				shadow = mix(shadow, s, blend);
			}
		}

	} else { //no soft shadows

		vec4 pssm_coord;
		float blur_factor;

		if (depth_z < CASCADE_LIGHT.shadow_split_offsets.x) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 0)

			pssm_coord = (CASCADE_LIGHT.shadow_matrix1 * v);
			blur_factor = 1.0;
		} else if (depth_z < CASCADE_LIGHT.shadow_split_offsets.y) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 1)

			pssm_coord = (CASCADE_LIGHT.shadow_matrix2 * v);
			// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
			blur_factor = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.y;
		} else if (depth_z < CASCADE_LIGHT.shadow_split_offsets.z) {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 2)

			pssm_coord = (CASCADE_LIGHT.shadow_matrix3 * v);
			// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
			blur_factor = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.z;
		} else {
			vec4 v = vec4(vertex, 1.0);

			BIAS_FUNC(v, 3)

			pssm_coord = (CASCADE_LIGHT.shadow_matrix4 * v);
			// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
			blur_factor = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.w;
		}

		pssm_coord /= pssm_coord.w;

		shadow = sample_directional_pcf_shadow(directional_shadow_atlas, CASCADE_SCENE.directional_shadow_pixel_size * CASCADE_LIGHT.soft_shadow_scale * (blur_factor + (1.0 - blur_factor) * float(CASCADE_LIGHT.blend_splits)), pssm_coord, CASCADE_SCENE.taa_frame_count);

		if (CASCADE_LIGHT.blend_splits) {
			float pssm_blend;
			float blur_factor2;

			if (depth_z < CASCADE_LIGHT.shadow_split_offsets.x) {
				vec4 v = vec4(vertex, 1.0);
				BIAS_FUNC(v, 1)
				pssm_coord = (CASCADE_LIGHT.shadow_matrix2 * v);
				pssm_blend = smoothstep(CASCADE_LIGHT.shadow_split_offsets.x - CASCADE_LIGHT.shadow_split_offsets.x * 0.1, CASCADE_LIGHT.shadow_split_offsets.x, depth_z);
				// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
				blur_factor2 = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.y;
			} else if (depth_z < CASCADE_LIGHT.shadow_split_offsets.y) {
				vec4 v = vec4(vertex, 1.0);
				BIAS_FUNC(v, 2)
				pssm_coord = (CASCADE_LIGHT.shadow_matrix3 * v);
				pssm_blend = smoothstep(CASCADE_LIGHT.shadow_split_offsets.y - CASCADE_LIGHT.shadow_split_offsets.y * 0.1, CASCADE_LIGHT.shadow_split_offsets.y, depth_z);
				// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
				blur_factor2 = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.z;
			} else if (depth_z < CASCADE_LIGHT.shadow_split_offsets.z) {
				vec4 v = vec4(vertex, 1.0);
				BIAS_FUNC(v, 3)
				pssm_coord = (CASCADE_LIGHT.shadow_matrix4 * v);
				pssm_blend = smoothstep(CASCADE_LIGHT.shadow_split_offsets.z - CASCADE_LIGHT.shadow_split_offsets.z * 0.1, CASCADE_LIGHT.shadow_split_offsets.z, depth_z);
				// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
				blur_factor2 = CASCADE_LIGHT.shadow_split_offsets.x / CASCADE_LIGHT.shadow_split_offsets.w;
			} else {
				pssm_blend = 0.0; //if no blend, same coord will be used (divide by z will result in same value, and already cached)
				blur_factor2 = 1.0;
			}

			pssm_coord /= pssm_coord.w;

			float shadow2 = sample_directional_pcf_shadow(directional_shadow_atlas, CASCADE_SCENE.directional_shadow_pixel_size * CASCADE_LIGHT.soft_shadow_scale * (blur_factor2 + (1.0 - blur_factor2) * float(CASCADE_LIGHT.blend_splits)), pssm_coord, CASCADE_SCENE.taa_frame_count);
			shadow = mix(shadow, shadow2, pssm_blend);
		}
	}
#undef BIAS_FUNC
}
