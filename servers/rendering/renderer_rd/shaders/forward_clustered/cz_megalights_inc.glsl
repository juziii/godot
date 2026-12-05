// Original CZ implementation of clustered stochastic local lighting.
// Four uniform proposals per shading slot, importance-resampled before any visibility work.
// A proposal with zero contribution must still count towards the normalization.

const uint CZ_ML_PROPOSALS = 4u;

struct CzMlRange {
	uint offset;
	uint first_word;
	uint end_word;
	uint first_item;
	uint end_item;
	uint count;
};

uint cz_ml_word(CzMlRange r, uint word) {
	uint base = word * 32u;
	uint first = uint(clamp(int(r.first_item) - int(base), 0, 32));
	uint end = uint(clamp(int(r.end_item) - int(base), 0, 32));
	return cluster_buffer.data[r.offset + word] & bitfieldInsert(0u, ~0u, int(first), int(end - first));
}

CzMlRange cz_ml_range(uint offset, uint depth_slice, bool enabled) {
	CzMlRange r = CzMlRange(offset, 0u, 0u, 0u, 0u, 0u);
	if (enabled) {
		cluster_get_item_range(offset + implementation_data.max_cluster_element_count_div_32 + depth_slice, r.first_item, r.end_item, r.first_word, r.end_word);
		for (uint i = r.first_word; i < r.end_word; i++) {
			r.count += uint(bitCount(cz_ml_word(r, i)));
		}
	}
	return r;
}

uint cz_ml_select_rank(CzMlRange r, uint rank) {
	for (uint i = r.first_word; i < r.end_word; i++) {
		uint bits = cz_ml_word(r, i);
		uint n = uint(bitCount(bits));
		if (rank < n) {
			for (uint j = 0u; j < rank; j++) {
				bits &= bits - 1u;
			}
			return i * 32u + uint(findLSB(bits));
		}
		rank -= n;
	}
	return 0u; // A caller can only pass a rank strictly below r.count.
}

// Stateless integer avalanche for per-pixel / frame strata.
uint cz_ml_hash(uint x) {
	x ^= x >> 16u;
	x *= 0x7feb352du;
	x ^= x >> 15u;
	x *= 0x846ca68bu;
	return x ^ (x >> 16u);
}

float cz_ml_random(inout uint state) {
	state += 0x9e3779b9u;
	return float(cz_ml_hash(state) >> 8u) * (1.0 / 16777216.0);
}

float cz_ml_weight(uint type, uint index, uint layers, bool lightmapped, vec3 vertex, vec3 normal) {
	vec3 position;
	vec3 color;
	float inv_range;
	uint mask;
	uint bake;
	if (type == 0u) {
		position = omni_lights.data[index].position;
		color = omni_lights.data[index].color;
		inv_range = omni_lights.data[index].inv_radius;
		mask = omni_lights.data[index].mask;
		bake = omni_lights.data[index].bake_mode;
	} else if (type == 1u) {
		position = spot_lights.data[index].position;
		color = spot_lights.data[index].color;
		inv_range = spot_lights.data[index].inv_radius;
		mask = spot_lights.data[index].mask;
		bake = spot_lights.data[index].bake_mode;
	} else {
		position = area_lights.data[index].position;
		color = area_lights.data[index].color;
		inv_range = area_lights.data[index].inv_radius;
		mask = area_lights.data[index].mask;
		bake = area_lights.data[index].bake_mode;
	}
	if ((layers & mask) == 0u || (lightmapped && bake == LIGHT_BAKE_STATIC)) {
		return 0.0;
	}
	// Approximate unshadowed influence, not a radiance clamp. Keep support for
	// grazing, backlit and wide-area lights whose real contribution is nonzero.
	vec3 to_light = position - vertex;
	float d2 = dot(to_light, to_light);
	float inv_d = inversesqrt(max(d2, 0.001));
	float facing = max(dot(normal, to_light * inv_d), 0.0625);
	float reach = max(1.0 - d2 * inv_range * inv_range, 0.0625);
	float energy = max(max(abs(color.r), abs(color.g)), abs(color.b));
	return max(energy, 0.00001) * facing * reach / max(d2, 0.01);
}
