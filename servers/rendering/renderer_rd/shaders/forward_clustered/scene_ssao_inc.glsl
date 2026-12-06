#define SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO (1u << 0)

void apply_screen_space_ao(float screen_ao, float direct_light_affect, float ao_channel_affect, inout float ao, inout float material_light_affect) {
	ao = min(ao, screen_ao);
	material_light_affect = mix(material_light_affect, max(material_light_affect, direct_light_affect), ao_channel_affect);
}
