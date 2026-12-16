/**************************************************************************/
/*  voxel_rt_gi.cpp                                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "voxel_rt_gi.h"

#include "core/math/math_funcs.h"
#include "core/templates/sort_array.h"
#include "servers/rendering/renderer_rd/environment/gi.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

#include <cstring>

using namespace RendererRD;

VoxelRTGI *VoxelRTGI::singleton = nullptr;

namespace {

constexpr uint16_t VGI_EDGE_ALL_BITS = 0x3Fu;
constexpr uint16_t VGI_EDGE_Y_BITS = (1u << 4) | (1u << 5);
constexpr uint16_t VGI_CELL_SOLID_BIT = 1u << 6;
constexpr uint16_t VGI_CELL_INDOOR_BIT = 1u << 7;
constexpr uint16_t VGI_SPLIT_MASK_BITS = 3u << 8;
constexpr uint16_t VGI_CELL_VALID_BIT = 1u << 12;
constexpr uint16_t VGI_FAST_TICKS_SHIFT = 13u;
constexpr uint16_t VGI_FAST_TICKS_MASK = 7u << VGI_FAST_TICKS_SHIFT;

_FORCE_INLINE_ float _vgi_luma(float p_r, float p_g, float p_b) {
	return 0.2126f * p_r + 0.7152f * p_g + 0.0722f * p_b;
}

constexpr uint32_t VGI_LIGHT_GRID_BIN_STRIDE = 8u;
constexpr uint32_t VGI_MAX_SHADOWED_LIGHTS = 512u;

_FORCE_INLINE_ uint32_t _vgi_hash_u32(uint32_t x) {
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	x = (x >> 16u) ^ x;
	return x;
}

_FORCE_INLINE_ uint32_t _vgi_pack_split_key(const Vector3i &p_world_cell, uint32_t p_level) {
	return (uint32_t(p_world_cell.x) & 0x3FFu) |
			((uint32_t(p_world_cell.y) & 0x3FFu) << 10u) |
			((uint32_t(p_world_cell.z) & 0x3FFu) << 20u) |
			((p_level & 1u) << 30u);
}

_FORCE_INLINE_ uint32_t _vgi_pack_logical_work_item(const Vector3i &p_cell, uint32_t p_level, uint32_t p_sub_part) {
	return (uint32_t(p_cell.x) & 0x3FFu) |
			((uint32_t(p_cell.y) & 0x3FFu) << 10u) |
			((uint32_t(p_cell.z) & 0x3FFu) << 20u) |
			((p_level & 1u) << 30u) |
			((p_sub_part & 1u) << 31u);
}

_FORCE_INLINE_ Vector3i _vgi_anchor_cell(const Vector3 &p_anchor_m, float p_cell_size_m) {
	float cs = MAX(p_cell_size_m, 0.01f);
	return Vector3i(
			int32_t(Math::round(p_anchor_m.x / cs)),
			int32_t(Math::round(p_anchor_m.y / cs)),
			int32_t(Math::round(p_anchor_m.z / cs)));
}

_FORCE_INLINE_ Vector3i _vgi_world_to_texel(const Vector3i &p_world_cell, const Vector3i &p_dims) {
	int32_t mx = p_world_cell.x % p_dims.x;
	int32_t my = p_world_cell.y % p_dims.y;
	int32_t mz = p_world_cell.z % p_dims.z;
	return Vector3i(
			mx < 0 ? mx + p_dims.x : mx,
			my < 0 ? my + p_dims.y : my,
			mz < 0 ? mz + p_dims.z : mz);
}

_FORCE_INLINE_ uint64_t _vgi_cell_flat_index(const Vector3i &p_texel, const Vector3i &p_dims) {
	return (uint64_t(p_texel.z) * uint64_t(p_dims.y) + uint64_t(p_texel.y)) * uint64_t(p_dims.x) + uint64_t(p_texel.x);
}

_FORCE_INLINE_ uint32_t _vgi_next_pow2(uint32_t v) {
	if (v <= 1u) {
		return 1u;
	}
	v--;
	v |= v >> 1;
	v |= v >> 2;
	v |= v >> 4;
	v |= v >> 8;
	v |= v >> 16;
	return v + 1u;
}

void _vgi_build_wrap_lut(int32_t p_anchor, int32_t p_dim, LocalVector<int32_t> &r_lut) {
	r_lut.resize(uint32_t(p_dim));
	int32_t cur = p_anchor % p_dim;
	if (cur < 0) {
		cur += p_dim;
	}
	for (int32_t i = 0; i < p_dim; i++) {
		r_lut[uint32_t(i)] = cur;
		cur++;
		if (cur == p_dim) {
			cur = 0;
		}
	}
}

void _vgi_split_wrapped_axis_intervals(int32_t p_rel0, int32_t p_span, int32_t p_dim, int32_t p_pad_neg, int32_t p_pad_pos, int32_t (&r_min)[2], int32_t (&r_max)[2], int32_t &r_count) {
	r_count = 0;
	if (p_span <= 0 || p_dim <= 0) {
		return;
	}
	if (p_span >= p_dim) {
		r_min[0] = 0;
		r_max[0] = p_dim;
		r_count = 1;
		return;
	}
	int32_t m0 = p_rel0 % p_dim;
	if (m0 < 0) {
		m0 += p_dim;
	}
	int32_t m1 = m0 + p_span;
	if (m1 <= p_dim) {
		int32_t a = MAX(0, m0 - p_pad_neg);
		int32_t b = MIN(p_dim, m1 + p_pad_pos);
		if (a < b) {
			r_min[0] = a;
			r_max[0] = b;
			r_count = 1;
		}
		return;
	}
	int32_t tail_a = MAX(0, m0 - p_pad_neg);
	int32_t head_b = MIN(p_dim, (m1 - p_dim) + p_pad_pos);
	if (head_b >= tail_a) {
		r_min[0] = 0;
		r_max[0] = p_dim;
		r_count = 1;
		return;
	}
	if (tail_a < p_dim) {
		r_min[r_count] = tail_a;
		r_max[r_count] = p_dim;
		r_count++;
	}
	if (head_b > 0) {
		r_min[r_count] = 0;
		r_max[r_count] = head_b;
		r_count++;
	}
}

template <typename T>
void _vgi_ensure_storage_buffer(RID &r_buf, uint32_t &r_capacity, uint32_t p_needed, bool p_enable_as_flags = false) {
	if (p_needed <= r_capacity && r_buf.is_valid()) {
		return;
	}
	if (r_buf.is_valid()) {
		RD::get_singleton()->free_rid(r_buf);
		r_buf = RID();
	}
	r_capacity = MAX(p_needed, 64u);
	uint32_t bytes = r_capacity * uint32_t(sizeof(T));
	uint32_t creation_bits = p_enable_as_flags ? RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT : 0u;
	(void)creation_bits;
	r_buf = RD::get_singleton()->storage_buffer_create(bytes);
}

void _vgi_free_rid(RID &r_rid) {
	if (r_rid.is_valid()) {
		RD::get_singleton()->free_rid(r_rid);
		r_rid = RID();
	}
}

struct StagingEntryCPU {
	uint32_t packed_coord;
	uint32_t split_slot;
	uint32_t skyvis_packed;
	uint32_t pad0;
	float sh_r[4];
	float sh_g[4];
	float sh_b[4];
};
static_assert(sizeof(StagingEntryCPU) == 64, "StagingEntryCPU must match std430 FVoxelRtGiStagingEntry (64 bytes)");
static_assert(sizeof(VoxelRTGI::FrameParamsUBO) == 656, "FrameParamsUBO size check");
static_assert(sizeof(VoxelRTGI::GPULight) == 64, "GPULight must match std430 FVoxelRtGiLight (64 bytes)");
static_assert(sizeof(VoxelRTGI::GPUInstanceMeta) == 16, "GPUInstanceMeta must match std430 FVoxelRtGiInstanceMeta (16 bytes)");
static_assert(sizeof(VoxelRTGI::GPUSplitEntry) == 64, "GPUSplitEntry must match std430 FVoxelRtGiSplitEntry (64 bytes)");
static_assert(sizeof(VoxelRTGI::PackedPrimitive) == 8, "PackedPrimitive must match std430 FVoxelRtGiPrimitive (8 bytes)");
static_assert(sizeof(VoxelRTGI::GPULightVisMeta) == 32, "GPULightVisMeta must match std430 FVoxelRtGiLightVisMeta (32 bytes)");

} // namespace

void VoxelRTGI::RenderBuffersVoxelRTGI::ensure_allocated(RenderSceneBuffersRD *p_rb, bool p_need_water, bool p_need_debug, bool p_need_final_gather, uint32_t p_sp_tile_size) {
	ERR_FAIL_NULL(p_rb);
	Size2i internal_size = p_rb->get_internal_size();
	Size2i target_half(MAX(1, internal_size.x >> 1), MAX(1, internal_size.y >> 1));

	if (half_size != target_half) {
		release_textures();
		p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI);
		p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI_FG);
		half_size = target_half;
	}

	if (p_need_water) {
		if (!p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_DEPTH)) {
			const RD::DataFormat depth_fmt = RenderSceneBuffersRD::get_depth_format(false, false, false);
			const uint32_t depth_usage = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
			water_depth = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_DEPTH, depth_fmt, depth_usage, RD::TEXTURE_SAMPLES_1, half_size);
		} else {
			water_depth = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_DEPTH);
		}

		if (!p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_NR)) {
			const uint32_t nr_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
			water_nr = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_NR, RD::DATA_FORMAT_R8G8B8A8_UNORM, nr_usage, RD::TEXTURE_SAMPLES_1, half_size);
		} else {
			water_nr = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_NR);
		}

		if (!p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_REFL)) {
			const uint32_t refl_usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
			water_refl = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_REFL, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, refl_usage, RD::TEXTURE_SAMPLES_1, half_size);
			RD::get_singleton()->texture_clear(water_refl, Color(0, 0, 0, 0), 0, 1, 0, 1);
		} else {
			water_refl = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_WATER_REFL);
		}

		if (water_depth.is_valid() && water_nr.is_valid()) {
			water_fb = FramebufferCacheRD::get_singleton()->get_cache_multiview(1, water_depth, water_nr);
		}
	}

	if (p_need_debug) {
		if (!p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_DEBUG)) {
			const uint32_t dbg_usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
			debug_tex = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_DEBUG, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, dbg_usage, RD::TEXTURE_SAMPLES_1, half_size);
			RD::get_singleton()->texture_clear(debug_tex, Color(0, 0, 0, 0), 0, 1, 0, 1);
		} else {
			debug_tex = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI, RB_TEX_VGI_DEBUG);
		}
	}

	if (p_need_final_gather) {
		const uint32_t target_tile = MAX(4u, p_sp_tile_size);
		const Size2i target_uniform((half_size.x + int(target_tile) - 1) / int(target_tile), (half_size.y + int(target_tile) - 1) / int(target_tile));
		const uint32_t target_adaptive_rows = MAX(16u, (uint32_t(target_uniform.y) + 3u) / 4u);
		const Size2i atlas_grid(target_uniform.x, target_uniform.y + int(target_adaptive_rows));
		const Size2i atlas_px(atlas_grid.x * 8, atlas_grid.y * 8);

		const uint32_t fg_usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		const StringName *hist_names[2] = { &RB_TEX_VGI_GI_HIST0, &RB_TEX_VGI_GI_HIST1 };
		const StringName *gbuf_names[2] = { &RB_TEX_VGI_GI_GBUF0, &RB_TEX_VGI_GI_GBUF1 };
		const StringName *rad_names[2] = { &RB_TEX_VGI_SP_RAD0, &RB_TEX_VGI_SP_RAD1 };

		if (sp_tile_size != target_tile || !p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_GI_RAW)) {
			p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI_FG);
			gi_raw = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_GI_RAW, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, half_size);
			gi_short_ao = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SHORT_AO, RD::DATA_FORMAT_R8G8B8A8_UNORM, fg_usage, RD::TEXTURE_SAMPLES_1, half_size);
			RD::get_singleton()->texture_clear(gi_raw, Color(0, 0, 0, 0), 0, 1, 0, 1);
			RD::get_singleton()->texture_clear(gi_short_ao, Color(0.5, 1.0, 0.5, 1.0), 0, 1, 0, 1);

			for (int i = 0; i < 2; i++) {
				gi_history[i] = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, *hist_names[i], RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, half_size);
				gi_history_gbuf[i] = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, *gbuf_names[i], RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, half_size);
				probe_rad[i] = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, *rad_names[i], RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, atlas_px);
				RD::get_singleton()->texture_clear(gi_history[i], Color(0, 0, 0, 0), 0, 1, 0, 1);
				RD::get_singleton()->texture_clear(gi_history_gbuf[i], Color(0, 0, 0, 0), 0, 1, 0, 1);
				RD::get_singleton()->texture_clear(probe_rad[i], Color(0, 0, 0, 0), 0, 1, 0, 1);
			}

			probe_pos = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_POS, RD::DATA_FORMAT_R32G32B32A32_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, atlas_grid);
			probe_norm = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_NORM, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, fg_usage, RD::TEXTURE_SAMPLES_1, atlas_grid);
			probe_screen_pos = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_SCREEN_POS, RD::DATA_FORMAT_R16G16_UINT, fg_usage, RD::TEXTURE_SAMPLES_1, atlas_grid);
			tile_adaptive = p_rb->create_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_TILE_ADAPTIVE, RD::DATA_FORMAT_R32G32_UINT, fg_usage, RD::TEXTURE_SAMPLES_1, target_uniform);
			RD::get_singleton()->texture_clear(probe_pos, Color(0, 0, 0, 0), 0, 1, 0, 1);
			RD::get_singleton()->texture_clear(probe_norm, Color(0, 0, 0, 0), 0, 1, 0, 1);
			RD::get_singleton()->texture_clear(probe_screen_pos, Color(0, 0, 0, 0), 0, 1, 0, 1);
			RD::get_singleton()->texture_clear(tile_adaptive, Color(0, 0, 0, 0), 0, 1, 0, 1);

			if (!adaptive_counter_buf.is_valid()) {
				uint32_t zeros[4] = { 0u, 0u, 0u, 0u };
				adaptive_counter_buf = RD::get_singleton()->storage_buffer_create(sizeof(zeros), Span<uint8_t>(reinterpret_cast<uint8_t *>(zeros), sizeof(zeros)));
			}

			sp_tile_size = target_tile;
			sp_uniform_grid = target_uniform;
			sp_adaptive_rows = target_adaptive_rows;
			has_history = false;
			history_ping = 0u;
		} else {
			gi_raw = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_GI_RAW);
			gi_short_ao = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SHORT_AO);
			for (int i = 0; i < 2; i++) {
				gi_history[i] = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, *hist_names[i]);
				gi_history_gbuf[i] = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, *gbuf_names[i]);
				probe_rad[i] = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, *rad_names[i]);
			}
			probe_pos = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_POS);
			probe_norm = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_NORM);
			probe_screen_pos = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_SCREEN_POS);
			tile_adaptive = p_rb->get_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_SP_TILE_ADAPTIVE);
			if (!adaptive_counter_buf.is_valid()) {
				uint32_t zeros[4] = { 0u, 0u, 0u, 0u };
				adaptive_counter_buf = RD::get_singleton()->storage_buffer_create(sizeof(zeros), Span<uint8_t>(reinterpret_cast<uint8_t *>(zeros), sizeof(zeros)));
			}
		}
	} else if (gi_raw.is_valid() || adaptive_counter_buf.is_valid() || p_rb->has_texture(RB_SCOPE_VOXEL_RT_GI_FG, RB_TEX_VGI_GI_RAW)) {
		p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI_FG);
		gi_raw = RID();
		gi_short_ao = RID();
		gi_history[0] = RID();
		gi_history[1] = RID();
		gi_history_gbuf[0] = RID();
		gi_history_gbuf[1] = RID();
		probe_rad[0] = RID();
		probe_rad[1] = RID();
		probe_pos = RID();
		probe_norm = RID();
		probe_screen_pos = RID();
		tile_adaptive = RID();
		_vgi_free_rid(adaptive_counter_buf);
		sp_tile_size = 0u;
		sp_uniform_grid = Size2i();
		sp_adaptive_rows = 0u;
		has_history = false;
		history_ping = 0u;
	}
}

void VoxelRTGI::RenderBuffersVoxelRTGI::release_textures() {
	water_fb = RID();
	water_depth = RID();
	water_nr = RID();
	water_refl = RID();
	debug_tex = RID();
	gi_raw = RID();
	gi_short_ao = RID();
	gi_history[0] = RID();
	gi_history[1] = RID();
	gi_history_gbuf[0] = RID();
	gi_history_gbuf[1] = RID();
	probe_rad[0] = RID();
	probe_rad[1] = RID();
	probe_pos = RID();
	probe_norm = RID();
	probe_screen_pos = RID();
	tile_adaptive = RID();
	_vgi_free_rid(adaptive_counter_buf);
	sp_tile_size = 0u;
	sp_uniform_grid = Size2i();
	sp_adaptive_rows = 0u;
	has_history = false;
	history_ping = 0u;
	prev_sun_scale = -1.0f;
	half_size = Size2i();
}

void VoxelRTGI::RenderBuffersVoxelRTGI::free_data() {
	release_textures();
}

VoxelRTGI::VoxelRTGI() {
	singleton = this;
}

VoxelRTGI::~VoxelRTGI() {
	if (singleton == this) {
		singleton = nullptr;
	}
}

void VoxelRTGI::init() {
	rt_supported.store(RD::get_singleton() && RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY), std::memory_order_release);
	shaders_initialized = false;
	light_vis_shader_initialized = false;
	shared_defaults_initialized = false;
	_ensure_shared_defaults();
}

void VoxelRTGI::free() {
	LocalVector<RID> remaining = world_owner.get_owned_list();
	for (uint32_t i = 0; i < remaining.size(); i++) {
		world_free(remaining[i]);
	}
	viewport_to_world.clear();
	{
		MutexLock lock(viewport_rd_mutex);
		viewport_to_water_refl_rd.clear();
		viewport_to_debug_rd.clear();
	}

	for (int i = 0; i < SKYVIS_VARIANT_MAX; i++) {
		skyvis_pipelines[i].free();
	}
	for (int i = 0; i < INJECT_VARIANT_MAX; i++) {
		inject_pipelines[i].free();
	}
	for (int i = 0; i < RESOLVE_VARIANT_MAX; i++) {
		resolve_pipelines[i].free();
	}
	for (int i = 0; i < SP_VARIANT_MAX; i++) {
		screen_probe_pipelines[i].free();
	}
	water_refl_pipeline.free();
	light_vis_pipeline.free();

	if (skyvis_version.is_valid()) {
		skyvis_shader.version_free(skyvis_version);
		skyvis_version = RID();
	}
	if (inject_version.is_valid()) {
		inject_shader.version_free(inject_version);
		inject_version = RID();
	}
	if (resolve_version.is_valid()) {
		resolve_shader.version_free(resolve_version);
		resolve_version = RID();
	}
	if (screen_probe_version.is_valid()) {
		screen_probe_shader.version_free(screen_probe_version);
		screen_probe_version = RID();
	}
	if (water_refl_version.is_valid()) {
		water_refl_shader.version_free(water_refl_version);
		water_refl_version = RID();
	}
	if (light_vis_version.is_valid()) {
		light_vis_shader.version_free(light_vis_version);
		light_vis_version = RID();
	}

	_vgi_free_rid(default_storage_buffer);
	_vgi_free_rid(default_mask_3d);
	_vgi_free_rid(nearest_clamp_sampler);
	_vgi_free_rid(linear_clamp_sampler);
	shaders_initialized = false;
	light_vis_shader_initialized = false;
	shared_defaults_initialized = false;
}

void VoxelRTGI::_ensure_shared_defaults() {
	if (shared_defaults_initialized || RD::get_singleton() == nullptr) {
		return;
	}
	{
		Vector<uint8_t> zeros;
		zeros.resize(256);
		memset(zeros.ptrw(), 0, zeros.size());
		default_storage_buffer = RD::get_singleton()->storage_buffer_create(256, zeros);
	}
	{
		RD::TextureFormat tf;
		tf.texture_type = RD::TEXTURE_TYPE_3D;
		tf.format = RD::DATA_FORMAT_R16_UINT;
		tf.width = 1u;
		tf.height = 1u;
		tf.depth = 1u;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		default_mask_3d = RD::get_singleton()->texture_create(tf, RD::TextureView());
		if (default_mask_3d.is_valid()) {
			RD::get_singleton()->texture_clear(default_mask_3d, Color(0, 0, 0, 0), 0, 1, 0, 1);
		}
	}
	{
		RD::SamplerState s;
		s.mag_filter = RD::SAMPLER_FILTER_NEAREST;
		s.min_filter = RD::SAMPLER_FILTER_NEAREST;
		s.mip_filter = RD::SAMPLER_FILTER_NEAREST;
		nearest_clamp_sampler = RD::get_singleton()->sampler_create(s);

		s.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		s.min_filter = RD::SAMPLER_FILTER_LINEAR;
		s.mip_filter = RD::SAMPLER_FILTER_LINEAR;
		linear_clamp_sampler = RD::get_singleton()->sampler_create(s);
	}
	shared_defaults_initialized = true;
}

void VoxelRTGI::_ensure_light_vis_shader() {
	_ensure_shared_defaults();
	if (light_vis_shader_initialized) {
		return;
	}
	Vector<String> modes;
	modes.push_back("");
	light_vis_shader.initialize(modes);
	light_vis_version = light_vis_shader.version_create();
	RID sh = light_vis_shader.version_get_shader(light_vis_version, 0);
	if (sh.is_null()) {
		ERR_PRINT("VoxelRTGI: voxel_rt_gi_light_vis shader failed to compile.");
		return;
	}
	light_vis_pipeline.create_compute_pipeline(sh);
	light_vis_shader_initialized = true;
}

void VoxelRTGI::_ensure_shaders() {
	_ensure_shared_defaults();
	_ensure_light_vis_shader();
	if (shaders_initialized || !rt_supported.load(std::memory_order_acquire)) {
		return;
	}

	bool ok = true;
	{
		Vector<String> modes;
		modes.push_back("");
		modes.push_back("#define MODE_CLEAR_CELLS\n");
		modes.push_back("#define MODE_CLEAR_SPLIT_SH\n");
		skyvis_shader.initialize(modes);
		skyvis_version = skyvis_shader.version_create();
		for (int i = 0; i < SKYVIS_VARIANT_MAX; i++) {
			RID sh = skyvis_shader.version_get_shader(skyvis_version, i);
			if (sh.is_null()) {
				ok = false;
			} else {
				skyvis_pipelines[i].create_compute_pipeline(sh);
			}
		}
	}

	{
		Vector<String> modes;
		modes.push_back("#define MODE_INJECT\n");
		modes.push_back("#define MODE_COMMIT_SCATTER\n");
		inject_shader.initialize(modes);
		inject_version = inject_shader.version_create();
		for (int i = 0; i < INJECT_VARIANT_MAX; i++) {
			RID sh = inject_shader.version_get_shader(inject_version, i);
			if (sh.is_null()) {
				ok = false;
			} else {
				inject_pipelines[i].create_compute_pipeline(sh);
			}
		}
	}

	{
		Vector<String> modes;
		modes.push_back("");
		modes.push_back("#define MODE_DEBUG_HIT\n");
		modes.push_back("#define MODE_TEMPORAL_ACCUM\n");
		modes.push_back("#define MODE_ATROUS_DENOISE\n");
		resolve_shader.initialize(modes);
		resolve_version = resolve_shader.version_create();
		for (int i = 0; i < RESOLVE_VARIANT_MAX; i++) {
			RID sh = resolve_shader.version_get_shader(resolve_version, i);
			if (sh.is_null()) {
				ok = false;
			} else {
				resolve_pipelines[i].create_compute_pipeline(sh);
			}
		}
	}

	{
		Vector<String> modes;
		modes.push_back("#define MODE_SP_PLACE_UNIFORM\n");
		modes.push_back("#define MODE_SP_PLACE_ADAPTIVE\n");
		modes.push_back("#define MODE_SP_TRACE\n");
		modes.push_back("#define MODE_SP_FILTER\n");
		modes.push_back("#define MODE_SP_CONVERT_IRR\n");
		modes.push_back("#define MODE_SP_SHORT_RANGE_AO\n");
		modes.push_back("#define MODE_SP_INTEGRATE\n");
		screen_probe_shader.initialize(modes);
		screen_probe_version = screen_probe_shader.version_create();
		for (int i = 0; i < SP_VARIANT_MAX; i++) {
			RID sh = screen_probe_shader.version_get_shader(screen_probe_version, i);
			if (sh.is_null()) {
				ok = false;
			} else {
				screen_probe_pipelines[i].create_compute_pipeline(sh);
			}
		}
	}

	{
		Vector<String> modes;
		modes.push_back("");
		water_refl_shader.initialize(modes);
		water_refl_version = water_refl_shader.version_create();
		RID sh = water_refl_shader.version_get_shader(water_refl_version, 0);
		if (sh.is_null()) {
			ok = false;
		} else {
			water_refl_pipeline.create_compute_pipeline(sh);
		}
	}

	if (!ok) {
		ERR_PRINT("VoxelRTGI: one or more compute shaders failed to compile; disabling VoxelRTGI.");
		rt_supported.store(false, std::memory_order_release);
		return;
	}

	shaders_initialized = true;
}

void VoxelRTGI::_free_proxy_entry(WorldState *p_world, ProxyEntry &p_entry) {
	_vgi_free_rid(p_entry.blas);
	_vgi_free_rid(p_entry.vertex_buffer);
	_vgi_free_rid(p_entry.index_buffer);
	if (p_entry.mat_alloc.is_valid()) {
		_free_primitives(p_world, p_entry.mat_alloc);
		p_entry.mat_alloc = PrimitiveAllocation();
	}
	p_entry.vertex_count = 0;
	p_entry.index_count = 0;
	p_entry.dirty_blas = false;
	p_entry.pending_gpu_upload = false;
	p_entry.pending_vertex_bytes.clear();
	p_entry.pending_index_bytes.clear();
}

bool VoxelRTGI::_materialize_proxy_entry(ProxyEntry &p_entry) {
	if (!p_entry.pending_gpu_upload) {
		return p_entry.blas.is_valid();
	}
	p_entry.pending_gpu_upload = false;

	const uint32_t v_count = p_entry.vertex_count;
	const uint32_t i_count = p_entry.index_count;
	if (v_count < 3 || i_count < 3 || p_entry.pending_vertex_bytes.size() < v_count * 12u || p_entry.pending_index_bytes.size() < i_count * 4u) {
		p_entry.pending_vertex_bytes.clear();
		p_entry.pending_index_bytes.clear();
		return false;
	}

	RD *rd = RD::get_singleton();
	p_entry.vertex_buffer = rd->vertex_buffer_create(
			p_entry.pending_vertex_bytes.size(),
			Span<uint8_t>(const_cast<uint8_t *>(p_entry.pending_vertex_bytes.ptr()), p_entry.pending_vertex_bytes.size()),
			RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
	p_entry.index_buffer = rd->index_buffer_create(
			i_count,
			RD::INDEX_BUFFER_FORMAT_UINT32,
			Span<uint8_t>(const_cast<uint8_t *>(p_entry.pending_index_bytes.ptr()), p_entry.pending_index_bytes.size()),
			false,
			RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
	p_entry.pending_vertex_bytes.clear();
	p_entry.pending_index_bytes.clear();

	RD::AccelerationStructureGeometry geom;
	geom.type = RD::AccelerationStructureGeometry::TYPE_TRIANGLES;
	geom.flags = RD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT;
	geom.geometry.triangles.vertex_buffer = p_entry.vertex_buffer;
	geom.geometry.triangles.vertex_format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
	geom.geometry.triangles.vertex_stride = 12;
	geom.geometry.triangles.vertex_count = v_count;
	geom.geometry.triangles.index_buffer = p_entry.index_buffer;
	geom.geometry.triangles.index_count = i_count;
	p_entry.blas = rd->blas_create(Span<RD::AccelerationStructureGeometry>(&geom, 1), RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
	p_entry.dirty_blas = true;

	if (p_entry.blas.is_null()) {
		_vgi_free_rid(p_entry.vertex_buffer);
		_vgi_free_rid(p_entry.index_buffer);
		p_entry.vertex_count = 0;
		p_entry.index_count = 0;
		p_entry.dirty_blas = false;
		return false;
	}
	return true;
}

VoxelRTGI::PrimitiveAllocation VoxelRTGI::_alloc_primitives(WorldState *p_world, uint32_t p_count, const PackedPrimitive *p_data) {
	if (p_count == 0) {
		return PrimitiveAllocation();
	}

	uint32_t best_idx = UINT32_MAX;
	for (uint32_t i = 0; i < p_world->primitive_free_list.size(); i++) {
		if (p_world->primitive_free_list[i].count >= p_count) {
			if (best_idx == UINT32_MAX || p_world->primitive_free_list[i].count < p_world->primitive_free_list[best_idx].count) {
				best_idx = i;
			}
		}
	}

	PrimitiveAllocation alloc;
	if (best_idx != UINT32_MAX) {
		PrimitiveAllocation &free_slot = p_world->primitive_free_list[best_idx];
		alloc.offset = free_slot.offset;
		alloc.count = p_count;
		free_slot.offset += p_count;
		free_slot.count -= p_count;
		if (free_slot.count == 0) {
			p_world->primitive_free_list.remove_at_unordered(best_idx);
		}
	} else {
		alloc.offset = p_world->primitive_bump;
		alloc.count = p_count;
		p_world->primitive_bump += p_count;
	}

	if (p_world->cpu_primitives.size() < p_world->primitive_bump) {
		p_world->cpu_primitives.resize(p_world->primitive_bump);
	}
	if (p_data != nullptr) {
		memcpy(p_world->cpu_primitives.ptr() + alloc.offset, p_data, p_count * sizeof(PackedPrimitive));
	} else {
		memset(p_world->cpu_primitives.ptr() + alloc.offset, 0, p_count * sizeof(PackedPrimitive));
	}

	p_world->primitive_dirty_min = MIN(p_world->primitive_dirty_min, alloc.offset);
	p_world->primitive_dirty_max_excl = MAX(p_world->primitive_dirty_max_excl, alloc.offset + p_count);
	return alloc;
}

void VoxelRTGI::_sync_primitives_buffer(WorldState *p_world) {
	if (!p_world->gpu_allocated || p_world->primitive_bump == 0) {
		return;
	}
	RD *rd = RD::get_singleton();
	if (p_world->primitive_buffer.is_null() || p_world->primitive_bump > p_world->primitive_capacity) {
		const uint32_t new_cap = _vgi_next_pow2(MAX(p_world->primitive_bump, 131072u));
		_vgi_free_rid(p_world->primitive_buffer);
		p_world->primitive_capacity = new_cap;
		p_world->primitive_buffer = rd->storage_buffer_create(new_cap * uint32_t(sizeof(PackedPrimitive)));
		p_world->primitive_full_upload_dirty = true;
	}

	if (p_world->primitive_full_upload_dirty) {
		rd->buffer_update(
				p_world->primitive_buffer,
				0,
				p_world->primitive_bump * uint32_t(sizeof(PackedPrimitive)),
				p_world->cpu_primitives.ptr());
		p_world->primitive_full_upload_dirty = false;
		p_world->primitive_dirty_min = UINT32_MAX;
		p_world->primitive_dirty_max_excl = 0;
	} else if (p_world->primitive_dirty_min < p_world->primitive_dirty_max_excl) {
		const uint32_t clamped_max = MIN(p_world->primitive_dirty_max_excl, p_world->primitive_bump);
		if (clamped_max > p_world->primitive_dirty_min) {
			const uint32_t dirty_count = clamped_max - p_world->primitive_dirty_min;
			rd->buffer_update(
					p_world->primitive_buffer,
					p_world->primitive_dirty_min * uint32_t(sizeof(PackedPrimitive)),
					dirty_count * uint32_t(sizeof(PackedPrimitive)),
					p_world->cpu_primitives.ptr() + p_world->primitive_dirty_min);
		}
		p_world->primitive_dirty_min = UINT32_MAX;
		p_world->primitive_dirty_max_excl = 0;
	}
}

void VoxelRTGI::_free_primitives(WorldState *p_world, PrimitiveAllocation p_alloc) {
	if (!p_alloc.is_valid()) {
		return;
	}
	p_world->primitive_free_list.push_back(p_alloc);
}

void VoxelRTGI::_release_world_rt_gi_resources(WorldState *p_world) {
	ERR_FAIL_NULL(p_world);

	// Free TLAS first so no BLAS is destroyed while still referenced by it.
	_vgi_free_rid(p_world->tlas);
	p_world->tlas_capacity = 0;

	for (KeyValue<uint64_t, ProxyEntry> &E : p_world->chunks) {
		_free_proxy_entry(p_world, E.value);
	}
	p_world->chunks.clear();

	for (KeyValue<uint64_t, ProxyEntry> &E : p_world->shared_assets) {
		_free_proxy_entry(p_world, E.value);
	}
	p_world->shared_assets.clear();
	p_world->dynamic_instances.clear();

	_vgi_free_rid(p_world->dummy_blas);
	_vgi_free_rid(p_world->dummy_vb);
	_vgi_free_rid(p_world->dummy_ib);
	p_world->dummy_blas_built = false;

	for (int i = 0; i < 2; i++) {
		_vgi_free_rid(p_world->edge_mask_3d[i]);
		_vgi_free_rid(p_world->sky_vis_3d[i]);
		_vgi_free_rid(p_world->sh_r_3d[i]);
		_vgi_free_rid(p_world->sh_g_3d[i]);
		_vgi_free_rid(p_world->sh_b_3d[i]);
		p_world->cpu_edge_masks[i].clear();
		p_world->edge_mask_upload_bytes[i].clear();
		p_world->cpu_texel_world_key[i].clear();
		p_world->cpu_skyvis_queued[i].clear();
		p_world->skyvis_pending_items[i].clear();
		p_world->dirty_active_boxes[i].clear();
		for (uint32_t b = 0; b < WorldState::ACTIVE_STRAT_BUCKETS; b++) {
			p_world->active_buckets[i][b].clear();
		}
		p_world->cpu_active_slot[i].clear();
		p_world->split_active_slot[i].clear();
		p_world->active_lut_x[i].clear();
		p_world->active_lut_y[i].clear();
		p_world->active_lut_z[i].clear();
		p_world->active_lut_valid[i] = false;
		p_world->edge_mask_dirty[i] = false;
		p_world->active_lists_full_rebuild[i] = false;
	}
	p_world->active_items_scratch.clear();
	p_world->active_buffer_upload_dirty = false;
	p_world->clear_cells_pending.clear();
	_vgi_free_rid(p_world->clear_work_buffer);
	p_world->clear_work_capacity = 0;

	_vgi_free_rid(p_world->primitive_buffer);
	p_world->primitive_capacity = 0;
	p_world->primitive_bump = 0;
	p_world->primitive_full_upload_dirty = false;
	p_world->primitive_dirty_min = UINT32_MAX;
	p_world->primitive_dirty_max_excl = 0;
	p_world->primitive_free_list.clear();
	p_world->cpu_primitives.clear();

	_vgi_free_rid(p_world->emissive_palette_buffer);

	_vgi_free_rid(p_world->instance_meta_buffer);
	p_world->instance_meta_capacity = 0;
	p_world->tlas_instances_scratch.clear();
	p_world->instance_meta_scratch.clear();

	_vgi_free_rid(p_world->split_lookup_buffer);
	p_world->split_lookup_mask = 0;
	_vgi_free_rid(p_world->split_pool_buffer);
	p_world->split_key_to_slot.clear();
	p_world->split_free_slots.clear();
	p_world->split_next_slot = 0;

	_vgi_free_rid(p_world->active_cell_buffer);
	p_world->active_cell_capacity = 0;
	p_world->active_cell_count = 0;
	_vgi_free_rid(p_world->skyvis_work_buffer);
	p_world->skyvis_work_capacity = 0;
	p_world->skyvis_pending_count = 0;

	_vgi_free_rid(p_world->staging_buffer);
	_vgi_free_rid(p_world->staging_counter_buffer);

	_vgi_free_rid(p_world->light_grid_buffer);
	p_world->light_grid_capacity = 0;

	if (!p_world->light_vis_gpu_allocated) {
		_vgi_free_rid(p_world->local_lights_buffer);
		p_world->local_lights_capacity = 0;
		_vgi_free_rid(p_world->view_light_map_buffer);
		p_world->view_light_map_capacity = 0;
		_vgi_free_rid(p_world->frame_params_ubo);
	}

	p_world->last_water_refl_rd = RID();
	p_world->last_debug_tex_rd = RID();
	p_world->has_prev_world_lighting = false;
	p_world->prev_light_count = 0u;
	p_world->prev_light_energy_sum = 0.0f;
	p_world->sh_fast_converge_remaining = 0u;
	p_world->tlas_valid = false;
	p_world->tlas_dirty = false;
	p_world->active_lists_full_rebuild[0] = false;
	p_world->active_lists_full_rebuild[1] = false;
	p_world->active_buffer_upload_dirty = false;
	p_world->split_tables_dirty = false;
	p_world->light_grid_dirty = false;
	p_world->gpu_allocated = false;
}

void VoxelRTGI::_release_world_light_vis_resources(WorldState *p_world) {
	ERR_FAIL_NULL(p_world);

	_vgi_free_rid(p_world->light_occ_3d);
	p_world->cpu_light_occ_masks.clear();
	p_world->light_occ_dirty = false;
	p_world->has_explicit_light_occ = false;

	_vgi_free_rid(p_world->light_vis_meta_buffer);
	p_world->light_vis_meta_capacity = 0;
	_vgi_free_rid(p_world->light_vis_bits_buffer);
	p_world->light_vis_bits_capacity = 0;
	p_world->light_vis_cache.clear();
	p_world->light_rid_to_vis_meta.clear();
	p_world->light_vis_layout_dirty = true;
	p_world->light_vis_gpu_allocated = false;

	if (!p_world->gpu_allocated) {
		_vgi_free_rid(p_world->local_lights_buffer);
		p_world->local_lights_capacity = 0;
		_vgi_free_rid(p_world->view_light_map_buffer);
		p_world->view_light_map_capacity = 0;
		_vgi_free_rid(p_world->frame_params_ubo);
	}
}

void VoxelRTGI::_release_world_gpu_resources(WorldState *p_world) {
	ERR_FAIL_NULL(p_world);
	p_world->light_vis_gpu_allocated = false;
	p_world->gpu_allocated = false;
	_release_world_rt_gi_resources(p_world);
	_release_world_light_vis_resources(p_world);
}

void VoxelRTGI::_ensure_world_light_vis_resources(WorldState *p_world) {
	ERR_FAIL_NULL(p_world);
	if (!p_world->config.enabled || !p_world->config.local_light_shadow_enabled) {
		return;
	}
	_ensure_light_vis_shader();
	if (!light_vis_shader_initialized || p_world->light_vis_gpu_allocated) {
		return;
	}

	const Vector3i l0_dims = p_world->config.l0_dims;
	ERR_FAIL_COND(l0_dims.x <= 0 || l0_dims.y <= 0 || l0_dims.z <= 0);
	const uint64_t total_cells = uint64_t(l0_dims.x) * uint64_t(l0_dims.y) * uint64_t(l0_dims.z);
	p_world->cpu_light_occ_masks.resize(uint32_t(total_cells));
	memset(p_world->cpu_light_occ_masks.ptr(), 0, size_t(total_cells) * sizeof(uint16_t));

	RD::TextureFormat tf_mask;
	tf_mask.texture_type = RD::TEXTURE_TYPE_3D;
	tf_mask.format = RD::DATA_FORMAT_R16_UINT;
	tf_mask.width = uint32_t(l0_dims.x);
	tf_mask.height = uint32_t(l0_dims.y);
	tf_mask.depth = uint32_t(l0_dims.z);
	tf_mask.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	p_world->light_occ_3d = RD::get_singleton()->texture_create(tf_mask, RD::TextureView());
	RD::get_singleton()->texture_clear(p_world->light_occ_3d, Color(0, 0, 0, 0), 0, 1, 0, 1);

	if (p_world->frame_params_ubo.is_null()) {
		p_world->frame_params_ubo = RD::get_singleton()->uniform_buffer_create(sizeof(FrameParamsUBO));
	}

	p_world->light_vis_gpu_allocated = true;
	p_world->light_occ_dirty = true;
	p_world->light_vis_layout_dirty = true;
	p_world->local_lights_upload_dirty = true;
}

void VoxelRTGI::_ensure_world_gpu_resources(WorldState *p_world) {
	ERR_FAIL_NULL(p_world);
	if (!rt_supported.load(std::memory_order_acquire) || p_world->force_no_rt_fallback || !p_world->config.enabled || p_world->config.tier == TIER_OFF) {
		return;
	}
	_ensure_shaders();
	if (!shaders_initialized || !rt_supported.load(std::memory_order_acquire) || p_world->gpu_allocated) {
		return;
	}

	const Vector3i dims[2] = { p_world->config.l0_dims, p_world->config.l1_dims };
	for (int lvl = 0; lvl < 2; lvl++) {
		ERR_FAIL_COND(dims[lvl].x <= 0 || dims[lvl].y <= 0 || dims[lvl].z <= 0);
		const uint64_t total_cells = uint64_t(dims[lvl].x) * uint64_t(dims[lvl].y) * uint64_t(dims[lvl].z);
		p_world->cpu_edge_masks[lvl].resize(uint32_t(total_cells));
		memset(p_world->cpu_edge_masks[lvl].ptr(), 0, size_t(total_cells) * sizeof(uint16_t));
		p_world->edge_mask_upload_bytes[lvl].resize(int64_t(total_cells * sizeof(uint16_t)));
		memset(p_world->edge_mask_upload_bytes[lvl].ptrw(), 0, p_world->edge_mask_upload_bytes[lvl].size());
		p_world->cpu_active_slot[lvl].resize(uint32_t(total_cells));
		memset(p_world->cpu_active_slot[lvl].ptr(), 0xFF, size_t(total_cells) * sizeof(uint32_t));
		p_world->split_active_slot[lvl].clear();
		p_world->dirty_active_boxes[lvl].clear();
		for (uint32_t b = 0; b < WorldState::ACTIVE_STRAT_BUCKETS; b++) {
			p_world->active_buckets[lvl][b].clear();
		}
		p_world->active_lut_valid[lvl] = false;
		p_world->cpu_texel_world_key[lvl].resize(int64_t(total_cells));
		memset(p_world->cpu_texel_world_key[lvl].ptrw(), 0, size_t(total_cells) * sizeof(uint32_t));
		p_world->cpu_skyvis_queued[lvl].resize(int64_t(total_cells));
		memset(p_world->cpu_skyvis_queued[lvl].ptrw(), 0, size_t(total_cells));
		p_world->edge_mask_dirty[lvl] = true;
		p_world->active_lists_full_rebuild[lvl] = true;

		RD::TextureFormat tf_mask;
		tf_mask.texture_type = RD::TEXTURE_TYPE_3D;
		tf_mask.format = RD::DATA_FORMAT_R16_UINT;
		tf_mask.width = uint32_t(dims[lvl].x);
		tf_mask.height = uint32_t(dims[lvl].y);
		tf_mask.depth = uint32_t(dims[lvl].z);
		tf_mask.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		p_world->edge_mask_3d[lvl] = RD::get_singleton()->texture_create(tf_mask, RD::TextureView());
		RD::get_singleton()->texture_clear(p_world->edge_mask_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);

		RD::TextureFormat tf_sky;
		tf_sky.texture_type = RD::TEXTURE_TYPE_3D;
		tf_sky.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		tf_sky.width = uint32_t(dims[lvl].x);
		tf_sky.height = uint32_t(dims[lvl].y);
		tf_sky.depth = uint32_t(dims[lvl].z);
		tf_sky.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		p_world->sky_vis_3d[lvl] = RD::get_singleton()->texture_create(tf_sky, RD::TextureView());
		RD::get_singleton()->texture_clear(p_world->sky_vis_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);

		RD::TextureFormat tf_sh = tf_sky;
		tf_sh.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		p_world->sh_r_3d[lvl] = RD::get_singleton()->texture_create(tf_sh, RD::TextureView());
		p_world->sh_g_3d[lvl] = RD::get_singleton()->texture_create(tf_sh, RD::TextureView());
		p_world->sh_b_3d[lvl] = RD::get_singleton()->texture_create(tf_sh, RD::TextureView());
		RD::get_singleton()->texture_clear(p_world->sh_r_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
		RD::get_singleton()->texture_clear(p_world->sh_g_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
		RD::get_singleton()->texture_clear(p_world->sh_b_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
	}

	// Emissive palette (64 vec4 RGBA entries).
	if (p_world->emissive_palette_data.is_empty()) {
		p_world->emissive_palette_data.resize(64 * 4);
		memset(p_world->emissive_palette_data.ptr(), 0, p_world->emissive_palette_data.size() * sizeof(float));
	}
	Vector<uint8_t> pal_bytes;
	pal_bytes.resize(p_world->emissive_palette_data.size() * sizeof(float));
	memcpy(pal_bytes.ptrw(), p_world->emissive_palette_data.ptr(), pal_bytes.size());
	p_world->emissive_palette_buffer = RD::get_singleton()->storage_buffer_create(uint32_t(pal_bytes.size()), pal_bytes);

	// Split lookup & pool.
	const uint32_t split_cap = MAX(256u, p_world->config.split_pool_capacity);
	const uint32_t lookup_len = _vgi_next_pow2(split_cap * 2u);
	p_world->split_lookup_mask = lookup_len - 1u;
	Vector<uint8_t> lookup_init;
	lookup_init.resize(int64_t(lookup_len) * 8);
	memset(lookup_init.ptrw(), 0xFF, lookup_init.size());
	p_world->split_lookup_buffer = RD::get_singleton()->storage_buffer_create(uint32_t(lookup_init.size()), lookup_init);

	Vector<uint8_t> split_pool_init;
	split_pool_init.resize(int64_t(split_cap) * sizeof(GPUSplitEntry));
	memset(split_pool_init.ptrw(), 0, split_pool_init.size());
	p_world->split_pool_buffer = RD::get_singleton()->storage_buffer_create(uint32_t(split_pool_init.size()), split_pool_init);

	// Staging buffer + counter.
	const uint32_t staging_cap = MAX(4096u, p_world->config.staging_capacity);
	p_world->staging_buffer = RD::get_singleton()->storage_buffer_create(staging_cap * uint32_t(sizeof(StagingEntryCPU)));
	p_world->staging_counter_buffer = RD::get_singleton()->storage_buffer_create(16);

	// Frame UBO.
	if (p_world->frame_params_ubo.is_null()) {
		p_world->frame_params_ubo = RD::get_singleton()->uniform_buffer_create(sizeof(FrameParamsUBO));
	}

	// Dummy 1-triangle BLAS + TLAS so accelerationStructureEXT descriptors are always valid.
	{
		const float dummy_verts[9] = { 0.0f, -10000.0f, 0.0f, 0.01f, -10000.0f, 0.0f, 0.0f, -10000.0f, 0.01f };
		const uint32_t dummy_idx[3] = { 0u, 1u, 2u };
		Vector<uint8_t> vb_bytes;
		vb_bytes.resize(sizeof(dummy_verts));
		memcpy(vb_bytes.ptrw(), dummy_verts, sizeof(dummy_verts));
		Vector<uint8_t> ib_bytes;
		ib_bytes.resize(sizeof(dummy_idx));
		memcpy(ib_bytes.ptrw(), dummy_idx, sizeof(dummy_idx));

		p_world->dummy_vb = RD::get_singleton()->vertex_buffer_create(vb_bytes.size(), Span<uint8_t>(vb_bytes.ptrw(), vb_bytes.size()), RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
		p_world->dummy_ib = RD::get_singleton()->index_buffer_create(3, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(ib_bytes.ptrw(), ib_bytes.size()), false, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);

		RD::AccelerationStructureGeometry geom;
		geom.type = RD::AccelerationStructureGeometry::TYPE_TRIANGLES;
		geom.flags = RD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT;
		geom.geometry.triangles.vertex_buffer = p_world->dummy_vb;
		geom.geometry.triangles.vertex_format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
		geom.geometry.triangles.vertex_stride = 12;
		geom.geometry.triangles.vertex_count = 3;
		geom.geometry.triangles.index_buffer = p_world->dummy_ib;
		geom.geometry.triangles.index_count = 3;
		p_world->dummy_blas = RD::get_singleton()->blas_create(Span<RD::AccelerationStructureGeometry>(&geom, 1), RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
		p_world->dummy_blas_built = false;
		p_world->tlas_capacity = 64u;
		p_world->tlas = RD::get_singleton()->tlas_create(p_world->tlas_capacity, RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
	}

	{
		const uint32_t prim_cap = _vgi_next_pow2(MAX(p_world->primitive_bump, 131072u));
		p_world->primitive_capacity = prim_cap;
		p_world->primitive_buffer = RD::get_singleton()->storage_buffer_create(prim_cap * uint32_t(sizeof(PackedPrimitive)));
		p_world->primitive_full_upload_dirty = p_world->primitive_bump > 0;
	}

	p_world->gpu_allocated = true;
	p_world->tlas_dirty = true;
	p_world->active_lists_full_rebuild[0] = true;
	p_world->active_lists_full_rebuild[1] = true;
	p_world->active_buffer_upload_dirty = true;
	p_world->split_tables_dirty = true;
	p_world->light_grid_dirty = true;
}

void VoxelRTGI::_rebuild_acceleration_structures(WorldState *p_world) {
	if (!p_world->tlas_dirty || !p_world->gpu_allocated) {
		return;
	}

	_sync_primitives_buffer(p_world);

	LocalVector<RID> blas_builds;
	p_world->tlas_instances_scratch.clear();
	p_world->instance_meta_scratch.clear();

	auto enqueue_proxy = [&](ProxyEntry &r_entry, const Transform3D &p_xform_m, uint32_t p_override_albedo) {
		if (r_entry.index_count < 3 || r_entry.vertex_count < 3 || r_entry.vertex_buffer.is_null() || r_entry.index_buffer.is_null()) {
			return;
		}
		if (r_entry.dirty_blas && r_entry.blas.is_valid()) {
			blas_builds.push_back(r_entry.blas);
			r_entry.dirty_blas = false;
		}
		if (r_entry.blas.is_null()) {
			return;
		}
		const uint32_t inst_idx = p_world->instance_meta_scratch.size();
		GPUInstanceMeta meta;
		meta.material_offset = r_entry.mat_alloc.offset;
		meta.material_count = r_entry.mat_alloc.count;
		meta.packed_albedo_flags = p_override_albedo;
		meta.pad0 = 0;
		p_world->instance_meta_scratch.push_back(meta);

		RD::AccelerationStructureInstance inst;
		inst.transform = p_xform_m;
		inst.id = inst_idx;
		inst.mask = 0xFF;
		inst.hit_sbt_range = RD::HitShaderBindingTableRange(1ULL << 32);
		inst.flags = RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
		inst.blas = r_entry.blas;
		p_world->tlas_instances_scratch.push_back(inst);
	};

	constexpr uint32_t MAX_UPLOADS_PER_FRAME = 16u;
	constexpr uint64_t MAX_UPLOAD_BYTES_PER_FRAME = 512u * 1024u;
	uint32_t uploads_this_frame = 0u;
	uint64_t upload_bytes_this_frame = 0u;
	bool has_remaining_pending_chunks = false;

	for (KeyValue<uint64_t, ProxyEntry> &E : p_world->chunks) {
		if (E.value.pending_gpu_upload) {
			const uint64_t chunk_bytes = uint64_t(E.value.pending_vertex_bytes.size()) + uint64_t(E.value.pending_index_bytes.size());
			if (uploads_this_frame == 0u || (uploads_this_frame < MAX_UPLOADS_PER_FRAME && upload_bytes_this_frame + chunk_bytes <= MAX_UPLOAD_BYTES_PER_FRAME)) {
				_materialize_proxy_entry(E.value);
				uploads_this_frame++;
				upload_bytes_this_frame += chunk_bytes;
			} else {
				has_remaining_pending_chunks = true;
				continue;
			}
		}
		enqueue_proxy(E.value, Transform3D(), 0u);
	}

	for (const KeyValue<uint64_t, DynamicInstanceRecord> &E : p_world->dynamic_instances) {
		ProxyEntry *asset = p_world->shared_assets.getptr(E.value.asset_key);
		if (asset != nullptr) {
			enqueue_proxy(*asset, E.value.transform_m, E.value.packed_albedo_flags);
		}
	}

	const uint32_t real_count = p_world->tlas_instances_scratch.size();
	p_world->tlas_valid = real_count > 0;

	RD::get_singleton()->draw_command_begin_label("VoxelRTGI.BuildAS");

	if (real_count == 0) {
		// Keep a masked-out dummy instance so TLAS stays valid in descriptors while has_tlas flag stays 0.
		if (p_world->dummy_blas.is_valid() && p_world->tlas.is_valid()) {
			if (!p_world->dummy_blas_built) {
				blas_builds.push_back(p_world->dummy_blas);
				p_world->dummy_blas_built = true;
			}
			RD::AccelerationStructureInstance dummy_inst;
			dummy_inst.transform = Transform3D();
			dummy_inst.id = 0;
			dummy_inst.mask = 0x00;
			dummy_inst.hit_sbt_range = RD::HitShaderBindingTableRange(1ULL << 32);
			dummy_inst.blas = p_world->dummy_blas;
			p_world->tlas_instances_scratch.push_back(dummy_inst);

			RD::TLASBuild tb;
			tb.tlas = p_world->tlas;
			tb.instances = Span<RD::AccelerationStructureInstance>(p_world->tlas_instances_scratch.ptr(), p_world->tlas_instances_scratch.size());
			RD::TLASBuild tlas_arr[1] = { tb };
			Error err = RD::get_singleton()->acceleration_structure_build_batch(Span<RID>(blas_builds.ptr(), blas_builds.size()), Span<RID>(), Span<RD::TLASBuild>(tlas_arr, 1));
			if (err == OK) {
				RD::get_singleton()->untracked_barrier();
			}
		}
		RD::get_singleton()->draw_command_end_label();
		p_world->tlas_dirty = has_remaining_pending_chunks;
		return;
	}

	if (real_count > p_world->tlas_capacity || p_world->tlas.is_null()) {
		_vgi_free_rid(p_world->tlas);
		p_world->tlas_capacity = _vgi_next_pow2(MAX(real_count, 64u));
		p_world->tlas = RD::get_singleton()->tlas_create(p_world->tlas_capacity, RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
		if (p_world->tlas.is_null()) {
			RD::get_singleton()->draw_command_end_label();
			ERR_FAIL_COND(p_world->tlas.is_null());
		}
	}

	_vgi_ensure_storage_buffer<GPUInstanceMeta>(p_world->instance_meta_buffer, p_world->instance_meta_capacity, real_count);
	RD::get_singleton()->buffer_update(p_world->instance_meta_buffer, 0, real_count * uint32_t(sizeof(GPUInstanceMeta)), p_world->instance_meta_scratch.ptr());

	RD::TLASBuild tb;
	tb.tlas = p_world->tlas;
	tb.instances = Span<RD::AccelerationStructureInstance>(p_world->tlas_instances_scratch.ptr(), p_world->tlas_instances_scratch.size());
	RD::TLASBuild tlas_arr[1] = { tb };

	Error err = RD::get_singleton()->acceleration_structure_build_batch(Span<RID>(blas_builds.ptr(), blas_builds.size()), Span<RID>(), Span<RD::TLASBuild>(tlas_arr, 1));
	if (err != OK) {
		p_world->tlas_valid = false;
		WARN_PRINT("VoxelRTGI: acceleration_structure_build_batch returned error " + itos(err));
	} else {
		RD::get_singleton()->untracked_barrier();
	}
	RD::get_singleton()->draw_command_end_label();
	p_world->tlas_dirty = has_remaining_pending_chunks;
}

void VoxelRTGI::_upload_local_lights_buffer(WorldState *p_world) {
	if (!p_world->local_lights_upload_dirty && p_world->local_lights_buffer.is_valid()) {
		return;
	}
	const uint32_t light_count = p_world->cpu_lights.size();
	if (light_count > 0) {
		_vgi_ensure_storage_buffer<GPULight>(p_world->local_lights_buffer, p_world->local_lights_capacity, light_count);
		LocalVector<GPULight> gpu_lights;
		gpu_lights.resize(light_count);

		for (uint32_t i = 0; i < light_count; i++) {
			const LightRecord &src = p_world->cpu_lights[i];
			GPULight &dst = gpu_lights[i];
			dst.position_m[0] = src.position_m.x;
			dst.position_m[1] = src.position_m.y;
			dst.position_m[2] = src.position_m.z;
			dst.radius_m = src.radius_m;
			dst.color[0] = src.color.x;
			dst.color[1] = src.color.y;
			dst.color[2] = src.color.z;
			dst.attenuation = src.attenuation;
			dst.direction[0] = src.direction.x;
			dst.direction[1] = src.direction.y;
			dst.direction[2] = src.direction.z;
			dst.cos_outer = src.cos_outer;
			dst.cone_scale = src.cone_scale;
			dst.emissive_core_radius_m = src.emissive_core_radius_m;
			dst.flags = src.flags;
			dst.shadow_slot = (p_world->config.local_light_shadow_enabled && (src.flags & 2u) != 0u && i < p_world->config.max_shadowed_lights && i < VGI_MAX_SHADOWED_LIGHTS)
					? i
					: UINT32_MAX;
		}
		RD::get_singleton()->buffer_update(p_world->local_lights_buffer, 0, light_count * uint32_t(sizeof(GPULight)), gpu_lights.ptr());
	}
	p_world->local_lights_upload_dirty = false;
}

void VoxelRTGI::_rebuild_light_grid(WorldState *p_world) {
	if (!p_world->light_grid_dirty || !p_world->gpu_allocated) {
		return;
	}

	const uint32_t light_count = p_world->cpu_lights.size();
	// Derive 8m bin grid covering the active L1 extents (up to 32x8x32 = 8192 bins).
	const float bin_size = MAX(p_world->light_grid_cell_size_m, 4.0f);
	const Vector3 l1_span = Vector3(p_world->config.l1_dims) * p_world->config.l1_cell_size_m;
	p_world->light_grid_origin_m = p_world->frame_params.anchor_l1_m;
	p_world->light_grid_dims = Vector3i(
			CLAMP(int32_t(Math::ceil(l1_span.x / bin_size)), 1, 32),
			CLAMP(int32_t(Math::ceil(l1_span.y / bin_size)), 1, 16),
			CLAMP(int32_t(Math::ceil(l1_span.z / bin_size)), 1, 32));

	const uint32_t bin_count = uint32_t(p_world->light_grid_dims.x) * uint32_t(p_world->light_grid_dims.y) * uint32_t(p_world->light_grid_dims.z);
	const uint32_t grid_ints = bin_count * VGI_LIGHT_GRID_BIN_STRIDE;

	_upload_local_lights_buffer(p_world);

	_vgi_ensure_storage_buffer<uint32_t>(p_world->light_grid_buffer, p_world->light_grid_capacity, grid_ints);
	LocalVector<uint32_t> bins;
	bins.resize(grid_ints);
	memset(bins.ptr(), 0xFF, grid_ints * sizeof(uint32_t));

	const Vector3 origin = p_world->light_grid_origin_m;
	const Vector3i gdims = p_world->light_grid_dims;
	for (uint32_t li = 0; li < light_count; li++) {
		const LightRecord &l = p_world->cpu_lights[li];
		const float r = MAX(l.radius_m, 0.1f);
		const Vector3 rel_min = (l.position_m - Vector3(r, r, r) - origin) / bin_size;
		const Vector3 rel_max = (l.position_m + Vector3(r, r, r) - origin) / bin_size;
		const int32_t x0 = MAX(0, int32_t(Math::floor(rel_min.x)));
		const int32_t y0 = MAX(0, int32_t(Math::floor(rel_min.y)));
		const int32_t z0 = MAX(0, int32_t(Math::floor(rel_min.z)));
		const int32_t x1 = MIN(gdims.x - 1, int32_t(Math::floor(rel_max.x)));
		const int32_t y1 = MIN(gdims.y - 1, int32_t(Math::floor(rel_max.y)));
		const int32_t z1 = MIN(gdims.z - 1, int32_t(Math::floor(rel_max.z)));
		for (int32_t bz = z0; bz <= z1; bz++) {
			for (int32_t by = y0; by <= y1; by++) {
				for (int32_t bx = x0; bx <= x1; bx++) {
					const uint32_t base = (uint32_t((bz * gdims.y + by) * gdims.x + bx)) * VGI_LIGHT_GRID_BIN_STRIDE;
					for (uint32_t s = 0; s < VGI_LIGHT_GRID_BIN_STRIDE; s++) {
						if (bins[base + s] == UINT32_MAX) {
							bins[base + s] = li;
							break;
						}
					}
				}
			}
		}
	}
	RD::get_singleton()->buffer_update(p_world->light_grid_buffer, 0, grid_ints * uint32_t(sizeof(uint32_t)), bins.ptr());
	p_world->light_grid_dirty = false;
}

void VoxelRTGI::_rebuild_active_and_skyvis_lists(WorldState *p_world) {
	if (!p_world->gpu_allocated) {
		return;
	}

	if (p_world->split_tables_dirty) {
		const uint32_t table_len = p_world->split_lookup_mask + 1u;
		LocalVector<uint32_t> table_u32;
		table_u32.resize(table_len * 2u);
		memset(table_u32.ptr(), 0xFF, table_u32.size() * sizeof(uint32_t));
		for (const KeyValue<uint32_t, uint32_t> &E : p_world->split_key_to_slot) {
			uint32_t idx = _vgi_hash_u32(E.key) & p_world->split_lookup_mask;
			for (uint32_t step = 0; step < 8u; step++) {
				const uint32_t probe = (idx + step) & p_world->split_lookup_mask;
				if (table_u32[probe * 2u] == UINT32_MAX || table_u32[probe * 2u] == E.key) {
					table_u32[probe * 2u] = E.key;
					table_u32[probe * 2u + 1u] = E.value;
					break;
				}
			}
		}
		RD::get_singleton()->buffer_update(p_world->split_lookup_buffer, 0, table_u32.size() * uint32_t(sizeof(uint32_t)), table_u32.ptr());
		p_world->split_tables_dirty = false;
	}

	const bool needs_work = p_world->active_lists_full_rebuild[0] || p_world->active_lists_full_rebuild[1] ||
			!p_world->dirty_active_boxes[0].is_empty() || !p_world->dirty_active_boxes[1].is_empty() ||
			p_world->active_buffer_upload_dirty;
	if (!needs_work) {
		return;
	}

	const Vector3i dims[2] = { p_world->config.l0_dims, p_world->config.l1_dims };
	const Vector3i anchor_cells[2] = {
		_vgi_anchor_cell(p_world->frame_params.anchor_l0_m, p_world->config.l0_cell_size_m),
		_vgi_anchor_cell(p_world->frame_params.anchor_l1_m, p_world->config.l1_cell_size_m)
	};

	for (uint32_t lvl = 0; lvl < 2u; lvl++) {
		const bool do_full = p_world->active_lists_full_rebuild[lvl];
		if (!do_full && p_world->dirty_active_boxes[lvl].is_empty()) {
			continue;
		}

		const uint16_t *masks = p_world->cpu_edge_masks[lvl].ptr();
		const Vector3i d = dims[lvl];
		const Vector3i ac = anchor_cells[lvl];
		if (!p_world->active_lut_valid[lvl] || p_world->active_lut_anchor[lvl] != ac ||
				p_world->active_lut_x[lvl].size() != uint32_t(d.x) ||
				p_world->active_lut_y[lvl].size() != uint32_t(d.y) ||
				p_world->active_lut_z[lvl].size() != uint32_t(d.z)) {
			_vgi_build_wrap_lut(ac.x, d.x, p_world->active_lut_x[lvl]);
			_vgi_build_wrap_lut(ac.y, d.y, p_world->active_lut_y[lvl]);
			_vgi_build_wrap_lut(ac.z, d.z, p_world->active_lut_z[lvl]);
			p_world->active_lut_anchor[lvl] = ac;
			p_world->active_lut_valid[lvl] = true;
		}
		const int32_t *lut_x = p_world->active_lut_x[lvl].ptr();
		const int32_t *lut_y = p_world->active_lut_y[lvl].ptr();
		const int32_t *lut_z = p_world->active_lut_z[lvl].ptr();
		const uint64_t stride_y = uint64_t(d.x);
		const uint64_t stride_z = uint64_t(d.y) * stride_y;

		const uint16_t near_surface_bits = VGI_CELL_SOLID_BIT | VGI_EDGE_ALL_BITS | VGI_CELL_INDOOR_BIT | VGI_SPLIT_MASK_BITS;
		const uint16_t self_surface_bits = VGI_EDGE_ALL_BITS | VGI_CELL_INDOOR_BIT | VGI_SPLIT_MASK_BITS;
		const uint16_t floor_below_bits = VGI_CELL_SOLID_BIT | VGI_EDGE_Y_BITS | VGI_CELL_INDOOR_BIT;

		auto fetch_valid_mask = [&](int32_t p_x, int32_t p_y, int32_t p_z) -> uint16_t {
			if (p_x < 0 || p_x >= d.x || p_y < 0 || p_y >= d.y || p_z < 0 || p_z >= d.z) {
				return 0u;
			}
			const uint64_t flat = uint64_t(lut_z[p_z]) * stride_z + uint64_t(lut_y[p_y]) * stride_y + uint64_t(lut_x[p_x]);
			return masks[flat];
		};

		auto eval_cell_keep = [&](int32_t p_x, int32_t p_y, int32_t p_z, uint16_t p_m) -> bool {
			if ((p_m & VGI_CELL_VALID_BIT) == 0u || (p_m & VGI_CELL_SOLID_BIT) != 0u) {
				return false;
			}
			// Prune high-altitude empty sky cells: keep only cells adjacent to surfaces/walls/indoors/floors.
			if ((p_m & self_surface_bits) != 0u) {
				return true;
			}
			const uint16_t nb[6] = {
				fetch_valid_mask(p_x - 1, p_y, p_z),
				fetch_valid_mask(p_x + 1, p_y, p_z),
				fetch_valid_mask(p_x, p_y - 1, p_z),
				fetch_valid_mask(p_x, p_y + 1, p_z),
				fetch_valid_mask(p_x, p_y, p_z - 1),
				fetch_valid_mask(p_x, p_y, p_z + 1),
			};
			for (int a = 0; a < 6; a++) {
				if ((nb[a] & VGI_CELL_VALID_BIT) != 0u && (nb[a] & near_surface_bits) != 0u) {
					return true;
				}
			}
			for (int32_t dy = 2; dy <= 3; dy++) {
				const uint16_t bm = fetch_valid_mask(p_x, p_y - dy, p_z);
				if ((bm & VGI_CELL_VALID_BIT) != 0u && (bm & floor_below_bits) != 0u) {
					return true;
				}
			}
			return false;
		};

		uint32_t *active_slots = p_world->cpu_active_slot[lvl].ptr();
		if (do_full) {
			for (uint32_t b = 0; b < WorldState::ACTIVE_STRAT_BUCKETS; b++) {
				p_world->active_buckets[lvl][b].clear();
			}
			memset(active_slots, 0xFF, size_t(p_world->cpu_active_slot[lvl].size()) * sizeof(uint32_t));
			p_world->split_active_slot[lvl].clear();
			p_world->dirty_active_boxes[lvl].clear();

			for (int32_t z = 0; z < d.z; z++) {
				const uint64_t z_off = uint64_t(lut_z[z]) * stride_z;
				const uint32_t z_bucket = uint32_t(z & 3) << 2u;
				for (int32_t y = 0; y < d.y; y++) {
					const uint64_t yz_off = z_off + uint64_t(lut_y[y]) * stride_y;
					for (int32_t x = 0; x < d.x; x++) {
						const uint64_t flat = yz_off + uint64_t(lut_x[x]);
						const uint16_t m = masks[flat];
						if (!eval_cell_keep(x, y, z, m)) {
							continue;
						}
						// Stratify into 16 interleaved XZ spatial buckets so partial-budget updates sample the whole domain uniformly.
						const uint32_t bucket_idx = uint32_t(x & 3) | z_bucket;
						LocalVector<uint64_t> &bucket = p_world->active_buckets[lvl][bucket_idx];
						const Vector3i lc(x, y, z);
						const uint32_t p0 = _vgi_pack_logical_work_item(lc, lvl, 0u);
						active_slots[flat] = bucket.size();
						bucket.push_back(uint64_t(p0) | (uint64_t(UINT32_MAX) << 32));
						if ((m & VGI_SPLIT_MASK_BITS) != 0u) {
							const uint32_t key = _vgi_pack_split_key(ac + lc, lvl);
							const uint32_t *slot_ptr = p_world->split_key_to_slot.getptr(key);
							if (slot_ptr != nullptr) {
								const uint32_t p1 = _vgi_pack_logical_work_item(lc, lvl, 1u);
								p_world->split_active_slot[lvl].insert(flat, bucket.size());
								bucket.push_back(uint64_t(p1) | (uint64_t(*slot_ptr) << 32));
							}
						}
					}
				}
			}

			p_world->active_lists_full_rebuild[lvl] = false;
			p_world->active_buffer_upload_dirty = true;
			continue;
		}

		auto swap_remove_from_bucket = [&](LocalVector<uint64_t> &r_bucket, uint32_t p_pos) {
			const uint32_t last = r_bucket.size() - 1u;
			if (p_pos != last) {
				const uint64_t moved = r_bucket[last];
				r_bucket[p_pos] = moved;
				const uint32_t mp = uint32_t(moved & 0xFFFFFFFFu);
				const int32_t mx = int32_t(mp & 0x3FFu);
				const int32_t my = int32_t((mp >> 10u) & 0x3FFu);
				const int32_t mz = int32_t((mp >> 20u) & 0x3FFu);
				const uint32_t msub = (mp >> 31u) & 1u;
				const uint64_t mflat = uint64_t(lut_z[mz]) * stride_z + uint64_t(lut_y[my]) * stride_y + uint64_t(lut_x[mx]);
				if (msub == 0u) {
					active_slots[mflat] = p_pos;
				} else {
					p_world->split_active_slot[lvl].insert(mflat, p_pos);
				}
			}
			r_bucket.resize(last);
		};

		for (uint32_t bi = 0; bi < p_world->dirty_active_boxes[lvl].size(); bi++) {
			const WorldState::ActiveDirtyBox &box = p_world->dirty_active_boxes[lvl][bi];
			const int32_t x0 = MAX(0, box.min_cell.x);
			const int32_t y0 = MAX(0, box.min_cell.y);
			const int32_t z0 = MAX(0, box.min_cell.z);
			const int32_t x1 = MIN(d.x, box.max_cell_excl.x);
			const int32_t y1 = MIN(d.y, box.max_cell_excl.y);
			const int32_t z1 = MIN(d.z, box.max_cell_excl.z);
			for (int32_t z = z0; z < z1; z++) {
				const uint64_t z_off = uint64_t(lut_z[z]) * stride_z;
				const uint32_t z_bucket = uint32_t(z & 3) << 2u;
				for (int32_t y = y0; y < y1; y++) {
					const uint64_t yz_off = z_off + uint64_t(lut_y[y]) * stride_y;
					for (int32_t x = x0; x < x1; x++) {
						const uint64_t flat = yz_off + uint64_t(lut_x[x]);
						const uint16_t m = masks[flat];
						const bool keep = eval_cell_keep(x, y, z, m);
						const uint32_t bucket_idx = uint32_t(x & 3) | z_bucket;
						LocalVector<uint64_t> &bucket = p_world->active_buckets[lvl][bucket_idx];
						const Vector3i lc(x, y, z);

						const uint32_t cur_p0_slot = active_slots[flat];
						if (keep) {
							if (cur_p0_slot == UINT32_MAX) {
								const uint32_t p0 = _vgi_pack_logical_work_item(lc, lvl, 0u);
								active_slots[flat] = bucket.size();
								bucket.push_back(uint64_t(p0) | (uint64_t(UINT32_MAX) << 32));
								p_world->active_buffer_upload_dirty = true;
							}
						} else if (cur_p0_slot != UINT32_MAX) {
							swap_remove_from_bucket(bucket, cur_p0_slot);
							active_slots[flat] = UINT32_MAX;
							p_world->active_buffer_upload_dirty = true;
						}

						const uint32_t *split_slot_ptr = nullptr;
						if (keep && (m & VGI_SPLIT_MASK_BITS) != 0u) {
							split_slot_ptr = p_world->split_key_to_slot.getptr(_vgi_pack_split_key(ac + lc, lvl));
						}
						uint32_t *cur_p1_slot_ptr = p_world->split_active_slot[lvl].getptr(flat);
						if (split_slot_ptr != nullptr) {
							const uint32_t p1 = _vgi_pack_logical_work_item(lc, lvl, 1u);
							const uint64_t desired_p1 = uint64_t(p1) | (uint64_t(*split_slot_ptr) << 32);
							if (cur_p1_slot_ptr == nullptr) {
								p_world->split_active_slot[lvl].insert(flat, bucket.size());
								bucket.push_back(desired_p1);
								p_world->active_buffer_upload_dirty = true;
							} else if (bucket[*cur_p1_slot_ptr] != desired_p1) {
								bucket[*cur_p1_slot_ptr] = desired_p1;
								p_world->active_buffer_upload_dirty = true;
							}
						} else if (cur_p1_slot_ptr != nullptr) {
							const uint32_t p1_slot = *cur_p1_slot_ptr;
							p_world->split_active_slot[lvl].erase(flat);
							swap_remove_from_bucket(bucket, p1_slot);
							p_world->active_buffer_upload_dirty = true;
						}
					}
				}
			}
		}
		p_world->dirty_active_boxes[lvl].clear();
	}

	if (!p_world->active_buffer_upload_dirty) {
		return;
	}

	uint32_t total_count = 0u;
	for (uint32_t lvl = 0; lvl < 2u; lvl++) {
		for (uint32_t b = 0; b < WorldState::ACTIVE_STRAT_BUCKETS; b++) {
			total_count += p_world->active_buckets[lvl][b].size();
		}
	}

	p_world->active_cell_count = total_count;
	if (total_count > 0u) {
		p_world->active_items_scratch.resize(total_count);
		uint64_t *dst = p_world->active_items_scratch.ptr();
		uint32_t write_pos = 0u;
		for (uint32_t lvl = 0; lvl < 2u; lvl++) {
			for (uint32_t b = 0; b < WorldState::ACTIVE_STRAT_BUCKETS; b++) {
				const LocalVector<uint64_t> &bucket = p_world->active_buckets[lvl][b];
				const uint32_t cnt = bucket.size();
				if (cnt > 0u) {
					memcpy(dst + write_pos, bucket.ptr(), size_t(cnt) * sizeof(uint64_t));
					write_pos += cnt;
				}
			}
		}
		_vgi_ensure_storage_buffer<uint64_t>(p_world->active_cell_buffer, p_world->active_cell_capacity, total_count);
		RD::get_singleton()->buffer_update(p_world->active_cell_buffer, 0, total_count * uint32_t(sizeof(uint64_t)), p_world->active_items_scratch.ptr());
		if (p_world->inject_cursor >= total_count) {
			p_world->inject_cursor = 0u;
		}
	} else {
		p_world->inject_cursor = 0u;
	}
	p_world->active_buffer_upload_dirty = false;
}

void VoxelRTGI::_dispatch_skyvis_and_inject(WorldState *p_world, uint32_t p_inject_dispatch) {
	if (!p_world->gpu_allocated) {
		return;
	}

	RD *rd = RD::get_singleton();

	// 1. Always upload coalesced dirty edge masks if modified since last frame.
	for (int lvl = 0; lvl < 2; lvl++) {
		if (p_world->edge_mask_dirty[lvl]) {
			const uint32_t byte_count = p_world->cpu_edge_masks[lvl].size() * uint32_t(sizeof(uint16_t));
			if (p_world->edge_mask_upload_bytes[lvl].size() != int64_t(byte_count)) {
				p_world->edge_mask_upload_bytes[lvl].resize(int64_t(byte_count));
			}
			memcpy(p_world->edge_mask_upload_bytes[lvl].ptrw(), p_world->cpu_edge_masks[lvl].ptr(), byte_count);
			rd->texture_update(p_world->edge_mask_3d[lvl], 0, p_world->edge_mask_upload_bytes[lvl]);
			p_world->edge_mask_dirty[lvl] = false;
		}
	}

	if (!p_world->clear_cells_pending.is_empty()) {
		const uint32_t clear_count = p_world->clear_cells_pending.size();
		_vgi_ensure_storage_buffer<uint32_t>(p_world->clear_work_buffer, p_world->clear_work_capacity, clear_count);
		rd->buffer_update(p_world->clear_work_buffer, 0, clear_count * uint32_t(sizeof(uint32_t)), p_world->clear_cells_pending.ptr());

		LocalVector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_world->frame_params_ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_world->clear_work_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 2, p_world->sky_vis_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 3, p_world->sky_vis_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, p_world->sh_r_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, p_world->sh_g_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 6, p_world->sh_b_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, p_world->sh_r_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 8, p_world->sh_g_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 9, p_world->sh_b_3d[1]));

		uint32_t push[4] = { clear_count, 0u, 0u, 0u };
		RID shader_rd = skyvis_shader.version_get_shader(skyvis_version, SKYVIS_VARIANT_CLEAR);
		RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
		rd->draw_command_begin_label("VoxelRTGI.ClearCells");
		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, skyvis_pipelines[SKYVIS_VARIANT_CLEAR].get_rid());
		rd->compute_list_bind_uniform_set(cl, uset, 0);
		rd->compute_list_set_push_constant(cl, push, sizeof(push));
		rd->compute_list_dispatch_threads(cl, clear_count, 1, 1);
		rd->compute_list_end();
		rd->draw_command_end_label();
		p_world->clear_cells_pending.clear();
	}

	const uint32_t pending_total = p_world->skyvis_pending_items[0].size() + p_world->skyvis_pending_items[1].size();
	p_world->skyvis_pending_count = pending_total;
	const uint32_t skyvis_dispatch = MIN(p_world->frame_params.skyvis_budget, pending_total);
	const uint32_t inject_dispatch = p_inject_dispatch;
	if (skyvis_dispatch == 0u && inject_dispatch == 0u) {
		return;
	}

	RID inst_meta_buf = p_world->instance_meta_buffer.is_valid() ? p_world->instance_meta_buffer : default_storage_buffer;
	RID prim_buf = p_world->primitive_buffer.is_valid() ? p_world->primitive_buffer : default_storage_buffer;
	RID light_buf = p_world->local_lights_buffer.is_valid() ? p_world->local_lights_buffer : default_storage_buffer;
	RID light_grid_buf = p_world->light_grid_buffer.is_valid() ? p_world->light_grid_buffer : default_storage_buffer;
	RID active_buf = p_world->active_cell_buffer.is_valid() ? p_world->active_cell_buffer : default_storage_buffer;

	if (skyvis_dispatch > 0u) {
		LocalVector<uint64_t> batch_items;
		batch_items.reserve(skyvis_dispatch);
		const Vector3i dims[2] = { p_world->config.l0_dims, p_world->config.l1_dims };
		const Vector3i anchor_cells[2] = {
			_vgi_anchor_cell(p_world->frame_params.anchor_l0_m, p_world->config.l0_cell_size_m),
			_vgi_anchor_cell(p_world->frame_params.anchor_l1_m, p_world->config.l1_cell_size_m)
		};
		for (int lvl = 0; lvl < 2 && batch_items.size() < skyvis_dispatch; lvl++) {
			LocalVector<uint64_t> &q = p_world->skyvis_pending_items[lvl];
			const uint32_t take = MIN(skyvis_dispatch - batch_items.size(), q.size());
			const uint32_t start_idx = q.size() - take;
			uint8_t *queued = p_world->cpu_skyvis_queued[lvl].ptrw();
			for (uint32_t i = start_idx; i < q.size(); i++) {
				const uint64_t entry = q[i];
				batch_items.push_back(entry);
				const uint32_t p = uint32_t(entry & 0xFFFFFFFFu);
				const uint32_t sub_part = (p >> 31u) & 1u;
				if (sub_part == 0u) {
					const Vector3i lc(int32_t(p & 0x3FFu), int32_t((p >> 10u) & 0x3FFu), int32_t((p >> 20u) & 0x3FFu));
					if (lc.x < dims[lvl].x && lc.y < dims[lvl].y && lc.z < dims[lvl].z) {
						const Vector3i tc = _vgi_world_to_texel(anchor_cells[lvl] + lc, dims[lvl]);
						queued[_vgi_cell_flat_index(tc, dims[lvl])] = 0u;
					}
				}
			}
			q.resize(start_idx);
		}
		p_world->skyvis_pending_count = p_world->skyvis_pending_items[0].size() + p_world->skyvis_pending_items[1].size();

		_vgi_ensure_storage_buffer<uint64_t>(p_world->skyvis_work_buffer, p_world->skyvis_work_capacity, batch_items.size());
		rd->buffer_update(p_world->skyvis_work_buffer, 0, batch_items.size() * uint32_t(sizeof(uint64_t)), batch_items.ptr());

		LocalVector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_world->frame_params_ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 1, p_world->tlas));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inst_meta_buf));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, prim_buf));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_world->emissive_palette_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_world->skyvis_work_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 6, p_world->edge_mask_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, p_world->edge_mask_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 8, p_world->sky_vis_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 9, p_world->sky_vis_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, p_world->split_pool_buffer));

		RID shader_rd = skyvis_shader.version_get_shader(skyvis_version, SKYVIS_VARIANT_TRACE);
		RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
		rd->draw_command_begin_label("VoxelRTGI.SkyVis");
		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, skyvis_pipelines[SKYVIS_VARIANT_TRACE].get_rid());
		rd->compute_list_bind_uniform_set(cl, uset, 0);
		rd->compute_list_dispatch_threads(cl, batch_items.size(), 1, 1);
		rd->compute_list_end();
		rd->draw_command_end_label();
	}

	if (inject_dispatch > 0u) {
		const uint32_t zero_counter[4] = { 0u, 0u, 0u, 0u };
		rd->buffer_update(p_world->staging_counter_buffer, 0, 16, zero_counter);

		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 1, p_world->tlas));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inst_meta_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, prim_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_world->emissive_palette_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, p_world->edge_mask_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, p_world->edge_mask_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 7, p_world->sky_vis_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, p_world->sky_vis_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, p_world->sh_r_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, p_world->sh_g_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 11, p_world->sh_b_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 12, p_world->sh_r_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 13, p_world->sh_g_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 14, p_world->sh_b_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 15, p_world->split_lookup_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 16, p_world->split_pool_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 17, active_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 18, light_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 19, light_grid_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 20, p_world->staging_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 21, p_world->staging_counter_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 22, nearest_clamp_sampler));

			uint32_t push[4] = { p_world->split_lookup_mask, p_world->active_cell_count, 0u, 0u };
			RID shader_rd = inject_shader.version_get_shader(inject_version, INJECT_VARIANT_INJECT);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.Inject");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, inject_pipelines[INJECT_VARIANT_INJECT].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, inject_dispatch, 1, 1);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Commit staging entries back to authoritative 3D SH textures + SplitPool.
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_world->staging_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, p_world->staging_counter_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 3, p_world->sh_r_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, p_world->sh_g_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, p_world->sh_b_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 6, p_world->sh_r_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, p_world->sh_g_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 8, p_world->sh_b_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, p_world->split_pool_buffer));

			RID shader_rd = inject_shader.version_get_shader(inject_version, INJECT_VARIANT_COMMIT);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.Commit");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, inject_pipelines[INJECT_VARIANT_COMMIT].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_dispatch_threads(cl, inject_dispatch, 1, 1);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		p_world->inject_cursor = (p_world->inject_cursor + inject_dispatch) % p_world->active_cell_count;
	}
}

void VoxelRTGI::_store_transform_mat4(const Transform3D &p_xform, float *r_out) {
	MaterialStorage::store_transform(p_xform, r_out);
}

void VoxelRTGI::_store_projection_mat4(const Projection &p_proj, float *r_out) {
	MaterialStorage::store_camera(p_proj, r_out);
}

RID VoxelRTGI::world_create() {
	RID rid = world_owner.make_rid();
	return rid;
}

void VoxelRTGI::world_free(RID p_world) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);

	_release_world_gpu_resources(world);

	LocalVector<RID> stale_vps;
	for (const KeyValue<RID, RID> &E : viewport_to_world) {
		if (E.value == p_world) {
			stale_vps.push_back(E.key);
		}
	}
	{
		MutexLock lock(viewport_rd_mutex);
		for (uint32_t i = 0; i < stale_vps.size(); i++) {
			viewport_to_world.erase(stale_vps[i]);
			viewport_to_water_refl_rd.erase(stale_vps[i]);
			viewport_to_debug_rd.erase(stale_vps[i]);
		}
	}

	world_owner.free(p_world);
}

void VoxelRTGI::viewport_bind_world(RID p_viewport, RID p_world) {
	ERR_FAIL_COND(p_viewport.is_null());
	if (p_world.is_null()) {
		viewport_to_world.erase(p_viewport);
		MutexLock lock(viewport_rd_mutex);
		viewport_to_water_refl_rd.erase(p_viewport);
		viewport_to_debug_rd.erase(p_viewport);
		return;
	}
	ERR_FAIL_COND(!world_owner.owns(p_world));
	viewport_to_world.insert(p_viewport, p_world);
}

RID VoxelRTGI::viewport_get_world(RID p_viewport) const {
	const RID *w = viewport_to_world.getptr(p_viewport);
	return w != nullptr ? *w : RID();
}

void VoxelRTGI::world_set_config(RID p_world, const Config &p_config) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);

	const bool was_rt_active = world->config.enabled && world->config.tier != TIER_OFF && !world->force_no_rt_fallback;
	const bool now_rt_active = p_config.enabled && p_config.tier != TIER_OFF && !world->force_no_rt_fallback && rt_supported.load(std::memory_order_acquire);
	const bool was_light_vis_active = world->config.enabled && world->config.local_light_shadow_enabled;
	const bool now_light_vis_active = p_config.enabled && p_config.local_light_shadow_enabled;
	const bool l0_dims_changed = world->config.l0_dims != p_config.l0_dims;
	const bool dims_changed = l0_dims_changed ||
			world->config.l1_dims != p_config.l1_dims ||
			world->config.split_pool_capacity != p_config.split_pool_capacity ||
			world->config.staging_capacity != p_config.staging_capacity;
	const bool light_vis_params_changed = l0_dims_changed ||
			world->config.l0_cell_size_m != p_config.l0_cell_size_m ||
			world->config.max_shadowed_lights != p_config.max_shadowed_lights;

	world->config = p_config;

	if (!now_rt_active) {
		if (world->gpu_allocated) {
			_release_world_rt_gi_resources(world);
		}
		MutexLock lock(viewport_rd_mutex);
		for (const KeyValue<RID, RID> &E : viewport_to_world) {
			if (E.value == p_world) {
				viewport_to_water_refl_rd.erase(E.key);
				viewport_to_debug_rd.erase(E.key);
			}
		}
	} else if (was_rt_active && dims_changed && world->gpu_allocated) {
		_release_world_rt_gi_resources(world);
	}

	if (!now_light_vis_active) {
		if (world->light_vis_gpu_allocated) {
			_release_world_light_vis_resources(world);
		}
	} else if (was_light_vis_active && l0_dims_changed && world->light_vis_gpu_allocated) {
		_release_world_light_vis_resources(world);
	}

	if (now_light_vis_active) {
		_ensure_world_light_vis_resources(world);
		if (light_vis_params_changed) {
			world->light_vis_layout_dirty = true;
			for (uint32_t i = 0; i < world->light_vis_cache.size(); i++) {
				world->light_vis_cache[i].dirty = true;
			}
		}
	}
	if (now_rt_active) {
		_ensure_world_gpu_resources(world);
	}
}

void VoxelRTGI::world_set_frame_params(RID p_world, const FrameParams &p_params) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	const bool l1_anchor_changed = world->frame_params.anchor_l1_m != p_params.anchor_l1_m;
	const bool l0_anchor_changed = world->frame_params.anchor_l0_m != p_params.anchor_l0_m;
	world->frame_params = p_params;
	if (l1_anchor_changed) {
		world->light_grid_dirty = true;
		world->active_lists_full_rebuild[1] = true;
	}
	if (l0_anchor_changed) {
		world->active_lists_full_rebuild[0] = true;
	}
}

void VoxelRTGI::world_set_debug_mode(RID p_world, uint32_t p_mode, const Color &p_fixed_color) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	world->debug_mode = p_mode;
	world->fixed_debug_color = p_fixed_color;
}

void VoxelRTGI::world_set_force_no_rt_fallback(RID p_world, bool p_force) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	world->force_no_rt_fallback = p_force;
	if (p_force && world->gpu_allocated) {
		_release_world_rt_gi_resources(world);
	}
}

void VoxelRTGI::world_upsert_chunk_proxy(RID p_world, uint64_t p_chunk_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	_ensure_world_gpu_resources(world);
	if (!world->gpu_allocated) {
		return;
	}

	ProxyEntry *existing = world->chunks.getptr(p_chunk_key);
	if (existing != nullptr) {
		_free_proxy_entry(world, *existing);
		world->chunks.erase(p_chunk_key);
	}

	const uint32_t v_count = uint32_t(p_vertices_bytes.size() / 12);
	const uint32_t i_count = uint32_t(p_indices_bytes.size() / 4);
	const uint32_t p_count = uint32_t(p_primitives_bytes.size() / sizeof(PackedPrimitive));
	if (v_count < 3 || i_count < 3 || (i_count % 3) != 0 || p_count < (i_count / 3)) {
		world->tlas_dirty = true;
		return;
	}

	ProxyEntry entry;
	entry.vertex_count = v_count;
	entry.index_count = i_count;
	entry.mat_alloc = _alloc_primitives(world, p_count, reinterpret_cast<const PackedPrimitive *>(p_primitives_bytes.ptr()));
	entry.pending_vertex_bytes = p_vertices_bytes;
	entry.pending_index_bytes = p_indices_bytes;
	entry.pending_gpu_upload = true;
	entry.dirty_blas = true;

	world->chunks.insert(p_chunk_key, entry);
	world->tlas_dirty = true;
}

void VoxelRTGI::world_remove_chunk_proxy(RID p_world, uint64_t p_chunk_key) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	ProxyEntry *existing = world->chunks.getptr(p_chunk_key);
	if (existing != nullptr) {
		_free_proxy_entry(world, *existing);
		world->chunks.erase(p_chunk_key);
		world->tlas_dirty = true;
	}
}

void VoxelRTGI::world_register_shared_asset(RID p_world, uint64_t p_asset_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	_ensure_world_gpu_resources(world);
	if (!world->gpu_allocated) {
		return;
	}

	ProxyEntry *existing = world->shared_assets.getptr(p_asset_key);
	if (existing != nullptr) {
		_free_proxy_entry(world, *existing);
		world->shared_assets.erase(p_asset_key);
	}

	const uint32_t v_count = uint32_t(p_vertices_bytes.size() / 12);
	const uint32_t i_count = uint32_t(p_indices_bytes.size() / 4);
	const uint32_t p_count = uint32_t(p_primitives_bytes.size() / sizeof(PackedPrimitive));
	if (v_count < 3 || i_count < 3 || (i_count % 3) != 0 || p_count < (i_count / 3)) {
		return;
	}

	ProxyEntry entry;
	entry.vertex_count = v_count;
	entry.index_count = i_count;
	entry.vertex_buffer = RD::get_singleton()->vertex_buffer_create(p_vertices_bytes.size(), Span<uint8_t>(const_cast<uint8_t *>(p_vertices_bytes.ptr()), p_vertices_bytes.size()), RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
	entry.index_buffer = RD::get_singleton()->index_buffer_create(i_count, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(const_cast<uint8_t *>(p_indices_bytes.ptr()), p_indices_bytes.size()), false, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
	entry.mat_alloc = _alloc_primitives(world, p_count, reinterpret_cast<const PackedPrimitive *>(p_primitives_bytes.ptr()));

	RD::AccelerationStructureGeometry geom;
	geom.type = RD::AccelerationStructureGeometry::TYPE_TRIANGLES;
	geom.flags = RD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT;
	geom.geometry.triangles.vertex_buffer = entry.vertex_buffer;
	geom.geometry.triangles.vertex_format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
	geom.geometry.triangles.vertex_stride = 12;
	geom.geometry.triangles.vertex_count = v_count;
	geom.geometry.triangles.index_buffer = entry.index_buffer;
	geom.geometry.triangles.index_count = i_count;
	entry.blas = RD::get_singleton()->blas_create(Span<RD::AccelerationStructureGeometry>(&geom, 1), RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
	entry.dirty_blas = true;

	if (entry.blas.is_null()) {
		_free_proxy_entry(world, entry);
		return;
	}

	world->shared_assets.insert(p_asset_key, entry);
	world->tlas_dirty = true;
}

void VoxelRTGI::world_unregister_shared_asset(RID p_world, uint64_t p_asset_key) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	ProxyEntry *existing = world->shared_assets.getptr(p_asset_key);
	if (existing != nullptr) {
		_free_proxy_entry(world, *existing);
		world->shared_assets.erase(p_asset_key);
		world->tlas_dirty = true;
	}
}

void VoxelRTGI::world_update_dynamic_instances(RID p_world, const PackedByteArray &p_instance_bytes, bool p_replace_all) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	if (!world->gpu_allocated) {
		return;
	}
	// Stride = 72 bytes:
	// uint64 instance_id (8) + uint64 asset_key (8) + float[12] basis_origin_3x4 (48) + uint32 packed_albedo (4) + uint32 flags (4)
	// flags bit 0 = remove when !p_replace_all
	constexpr int64_t RECORD_STRIDE = 72;
	ERR_FAIL_COND((p_instance_bytes.size() % RECORD_STRIDE) != 0);

	if (p_replace_all) {
		world->dynamic_instances.clear();
	}

	const uint8_t *ptr = p_instance_bytes.ptr();
	const int64_t count = p_instance_bytes.size() / RECORD_STRIDE;
	for (int64_t i = 0; i < count; i++) {
		const uint8_t *rec = ptr + i * RECORD_STRIDE;
		uint64_t inst_id = 0;
		uint64_t asset_key = 0;
		float m[12] = {};
		uint32_t packed_albedo = 0;
		uint32_t flags = 0;
		memcpy(&inst_id, rec + 0, 8);
		memcpy(&asset_key, rec + 8, 8);
		memcpy(m, rec + 16, 48);
		memcpy(&packed_albedo, rec + 64, 4);
		memcpy(&flags, rec + 68, 4);

		if ((flags & 1u) != 0u && !p_replace_all) {
			world->dynamic_instances.erase(inst_id);
			continue;
		}

		DynamicInstanceRecord d;
		d.instance_id = inst_id;
		d.asset_key = asset_key;
		d.transform_m.basis.rows[0] = Vector3(m[0], m[1], m[2]);
		d.transform_m.origin.x = m[3];
		d.transform_m.basis.rows[1] = Vector3(m[4], m[5], m[6]);
		d.transform_m.origin.y = m[7];
		d.transform_m.basis.rows[2] = Vector3(m[8], m[9], m[10]);
		d.transform_m.origin.z = m[11];
		d.packed_albedo_flags = packed_albedo;
		d.flags = flags;
		world->dynamic_instances.insert(inst_id, d);
	}
	world->tlas_dirty = true;
}

void VoxelRTGI::world_upload_voxel_masks(RID p_world, uint32_t p_level, const Vector3i &p_box_min, const Vector3i &p_box_size, const PackedByteArray &p_masks_u16_bytes, const PackedByteArray &p_split_keys_bytes, bool p_clear_box_only) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	_ensure_world_light_vis_resources(world);
	_ensure_world_gpu_resources(world);
	if (p_level > 2u) {
		return;
	}
	if (p_box_size.x <= 0 || p_box_size.y <= 0 || p_box_size.z <= 0) {
		return;
	}

	const uint64_t expected_count = uint64_t(p_box_size.x) * uint64_t(p_box_size.y) * uint64_t(p_box_size.z);
	if (!p_clear_box_only && uint64_t(p_masks_u16_bytes.size()) < expected_count * sizeof(uint16_t)) {
		ERR_FAIL_MSG("VoxelRTGI: world_upload_voxel_masks buffer smaller than box_size.");
	}

	auto mark_overlapping_lights_dirty = [&](const Vector3i &p_min, const Vector3i &p_size) {
		if (!world->light_vis_gpu_allocated || world->light_vis_cache.is_empty()) {
			return;
		}
		const int32_t bx0 = p_min.x - 1;
		const int32_t by0 = p_min.y - 1;
		const int32_t bz0 = p_min.z - 1;
		const int32_t bx1 = p_min.x + p_size.x + 1;
		const int32_t by1 = p_min.y + p_size.y + 1;
		const int32_t bz1 = p_min.z + p_size.z + 1;
		for (uint32_t i = 0; i < world->light_vis_cache.size(); i++) {
			LightVisCacheEntry &entry = world->light_vis_cache[i];
			if (entry.dirty) {
				continue;
			}
			const int32_t lx0 = entry.box_min[0];
			const int32_t ly0 = entry.box_min[1];
			const int32_t lz0 = entry.box_min[2];
			const int32_t lx1 = lx0 + entry.box_dims[0];
			const int32_t ly1 = ly0 + entry.box_dims[1];
			const int32_t lz1 = lz0 + entry.box_dims[2];
			if (lx0 < bx1 && lx1 > bx0 && ly0 < by1 && ly1 > by0 && lz0 < bz1 && lz1 > bz0) {
				entry.dirty = true;
			}
		}
	};

	const uint16_t *src_masks = p_clear_box_only ? nullptr : reinterpret_cast<const uint16_t *>(p_masks_u16_bytes.ptr());
	if (p_level == 2u) {
		if (!world->light_vis_gpu_allocated) {
			return;
		}
		const Vector3i dims = world->config.l0_dims;
		uint16_t *dst_occ = world->cpu_light_occ_masks.ptr();
		uint64_t src_idx = 0;
		for (int32_t dz = 0; dz < p_box_size.z; dz++) {
			for (int32_t dy = 0; dy < p_box_size.y; dy++) {
				for (int32_t dx = 0; dx < p_box_size.x; dx++, src_idx++) {
					const Vector3i wc(p_box_min.x + dx, p_box_min.y + dy, p_box_min.z + dz);
					const Vector3i tc = _vgi_world_to_texel(wc, dims);
					const uint64_t flat = _vgi_cell_flat_index(tc, dims);
					dst_occ[flat] = p_clear_box_only ? 0u : src_masks[src_idx];
				}
			}
		}
		world->has_explicit_light_occ = true;
		world->light_occ_dirty = true;
		mark_overlapping_lights_dirty(p_box_min, p_box_size);
		return;
	}

	if (p_level == 0u && world->light_vis_gpu_allocated && !world->has_explicit_light_occ) {
		const Vector3i dims = world->config.l0_dims;
		uint16_t *dst_occ = world->cpu_light_occ_masks.ptr();
		uint64_t src_idx = 0;
		for (int32_t dz = 0; dz < p_box_size.z; dz++) {
			for (int32_t dy = 0; dy < p_box_size.y; dy++) {
				for (int32_t dx = 0; dx < p_box_size.x; dx++, src_idx++) {
					const Vector3i wc(p_box_min.x + dx, p_box_min.y + dy, p_box_min.z + dz);
					const Vector3i tc = _vgi_world_to_texel(wc, dims);
					const uint64_t flat = _vgi_cell_flat_index(tc, dims);
					dst_occ[flat] = p_clear_box_only ? 0u : src_masks[src_idx];
				}
			}
		}
		world->light_occ_dirty = true;
		mark_overlapping_lights_dirty(p_box_min, p_box_size);
	}

	if (!world->gpu_allocated) {
		return;
	}

	const Vector3i dims = p_level == 0u ? world->config.l0_dims : world->config.l1_dims;
	const Vector3i anchor_cell = p_level == 0u
			? _vgi_anchor_cell(world->frame_params.anchor_l0_m, world->config.l0_cell_size_m)
			: _vgi_anchor_cell(world->frame_params.anchor_l1_m, world->config.l1_cell_size_m);
	uint16_t *dst_masks = world->cpu_edge_masks[p_level].ptr();
	uint32_t *world_keys = world->cpu_texel_world_key[p_level].ptrw();
	uint8_t *queued = world->cpu_skyvis_queued[p_level].ptrw();
	const uint32_t split_cap = MAX(256u, world->config.split_pool_capacity);
	bool any_mask_changed = false;
	bool any_active_relevant_changed = false;

	uint64_t src_idx = 0;
	for (int32_t dz = 0; dz < p_box_size.z; dz++) {
		for (int32_t dy = 0; dy < p_box_size.y; dy++) {
			for (int32_t dx = 0; dx < p_box_size.x; dx++, src_idx++) {
				const Vector3i wc(p_box_min.x + dx, p_box_min.y + dy, p_box_min.z + dz);
				const Vector3i tc = _vgi_world_to_texel(wc, dims);
				const uint64_t flat = _vgi_cell_flat_index(tc, dims);
				const uint16_t old_mask = dst_masks[flat];
				uint16_t new_mask = p_clear_box_only ? 0u : src_masks[src_idx];

				const uint32_t wc_key = p_clear_box_only
						? 0u
						: ((uint32_t(wc.x) & 0x3FFu) | ((uint32_t(wc.y) & 0x3FFu) << 10u) | ((uint32_t(wc.z) & 0x3FFu) << 20u) | (1u << 31u));
				const bool wrapped_or_solids_flipped = (world_keys[flat] != wc_key) || ((old_mask & VGI_CELL_SOLID_BIT) != (new_mask & VGI_CELL_SOLID_BIT));
				if (wrapped_or_solids_flipped) {
					world_keys[flat] = wc_key;
					queued[flat] = 0u;
					const uint32_t clear_item = (uint32_t(tc.x) & 0x3FFu) |
							((uint32_t(tc.y) & 0x3FFu) << 10u) |
							((uint32_t(tc.z) & 0x3FFu) << 20u) |
							((p_level & 1u) << 30u);
					world->clear_cells_pending.push_back(clear_item);
				}

				const uint32_t key = _vgi_pack_split_key(wc, p_level);
				const bool is_valid_air = !p_clear_box_only && ((new_mask & VGI_CELL_VALID_BIT) != 0u) && ((new_mask & VGI_CELL_SOLID_BIT) == 0u);
				const bool needs_split = is_valid_air && ((new_mask & VGI_SPLIT_MASK_BITS) != 0u);
				uint32_t *existing_slot = world->split_key_to_slot.getptr(key);
				uint32_t assigned_slot = existing_slot != nullptr ? *existing_slot : UINT32_MAX;
				bool split_slot_changed = false;
				if (needs_split) {
					if (existing_slot == nullptr) {
						uint32_t slot = UINT32_MAX;
						if (!world->split_free_slots.is_empty()) {
							slot = world->split_free_slots[world->split_free_slots.size() - 1];
							world->split_free_slots.resize(world->split_free_slots.size() - 1);
						} else if (world->split_next_slot < split_cap) {
							slot = world->split_next_slot++;
						}
						if (slot < split_cap) {
							world->split_key_to_slot.insert(key, slot);
							world->split_tables_dirty = true;
							assigned_slot = slot;
							split_slot_changed = true;
						}
					}
				} else if (existing_slot != nullptr) {
					world->split_free_slots.push_back(*existing_slot);
					world->split_key_to_slot.erase(key);
					world->split_tables_dirty = true;
					assigned_slot = UINT32_MAX;
					split_slot_changed = true;
				}

				uint16_t final_mask = new_mask;
				if (is_valid_air) {
					// Boost fast ticks so newly streamed or modified air cells converge immediately in inject pass,
					// and queue sky visibility tracing right after masks arrive instead of racing ahead of upload.
					final_mask = (new_mask & ~VGI_FAST_TICKS_MASK) | (7u << VGI_FAST_TICKS_SHIFT);
					const Vector3i lc = wc - anchor_cell;
					if (lc.x >= 0 && lc.x < dims.x && lc.y >= 0 && lc.y < dims.y && lc.z >= 0 && lc.z < dims.z && queued[flat] == 0u) {
						queued[flat] = 1u;
						const uint32_t p0 = _vgi_pack_logical_work_item(lc, p_level, 0u);
						world->skyvis_pending_items[p_level].push_back(uint64_t(p0) | (uint64_t(UINT32_MAX) << 32));
						if (needs_split && assigned_slot < split_cap) {
							const uint32_t p1 = _vgi_pack_logical_work_item(lc, p_level, 1u);
							world->skyvis_pending_items[p_level].push_back(uint64_t(p1) | (uint64_t(assigned_slot) << 32));
						}
					}
				}
				dst_masks[flat] = final_mask;

				if (final_mask != old_mask || wrapped_or_solids_flipped) {
					any_mask_changed = true;
				}
				if ((old_mask & ~VGI_FAST_TICKS_MASK) != (new_mask & ~VGI_FAST_TICKS_MASK) || wrapped_or_solids_flipped || split_slot_changed) {
					any_active_relevant_changed = true;
				}
			}
		}
	}
	world->skyvis_pending_count = world->skyvis_pending_items[0].size() + world->skyvis_pending_items[1].size();

	// Optional explicit split keys list (if caller provides extra keys).
	bool extra_split_added = false;
	if (!p_split_keys_bytes.is_empty() && (p_split_keys_bytes.size() % 4) == 0) {
		const uint32_t *keys = reinterpret_cast<const uint32_t *>(p_split_keys_bytes.ptr());
		const uint32_t kcount = uint32_t(p_split_keys_bytes.size() / 4);
		for (uint32_t k = 0; k < kcount; k++) {
			if (!world->split_key_to_slot.has(keys[k])) {
				uint32_t slot = UINT32_MAX;
				if (!world->split_free_slots.is_empty()) {
					slot = world->split_free_slots[world->split_free_slots.size() - 1];
					world->split_free_slots.resize(world->split_free_slots.size() - 1);
				} else if (world->split_next_slot < split_cap) {
					slot = world->split_next_slot++;
				}
				if (slot < split_cap) {
					world->split_key_to_slot.insert(keys[k], slot);
					world->split_tables_dirty = true;
					extra_split_added = true;
				}
			}
		}
	}

	if (any_mask_changed) {
		world->edge_mask_dirty[p_level] = true;
	}
	if (extra_split_added) {
		world->active_lists_full_rebuild[p_level] = true;
		world->dirty_active_boxes[p_level].clear();
	} else if (any_active_relevant_changed && !world->active_lists_full_rebuild[p_level]) {
		int32_t rx0[2], rx1[2], ry0[2], ry1[2], rz0[2], rz1[2];
		int32_t cx = 0, cy = 0, cz = 0;
		_vgi_split_wrapped_axis_intervals(p_box_min.x - anchor_cell.x, p_box_size.x, dims.x, 1, 1, rx0, rx1, cx);
		_vgi_split_wrapped_axis_intervals(p_box_min.y - anchor_cell.y, p_box_size.y, dims.y, 1, 3, ry0, ry1, cy);
		_vgi_split_wrapped_axis_intervals(p_box_min.z - anchor_cell.z, p_box_size.z, dims.z, 1, 1, rz0, rz1, cz);
		for (int32_t iz = 0; iz < cz; iz++) {
			for (int32_t iy = 0; iy < cy; iy++) {
				for (int32_t ix = 0; ix < cx; ix++) {
					WorldState::ActiveDirtyBox db;
					db.min_cell = Vector3i(rx0[ix], ry0[iy], rz0[iz]);
					db.max_cell_excl = Vector3i(rx1[ix], ry1[iy], rz1[iz]);
					world->dirty_active_boxes[p_level].push_back(db);
				}
			}
		}
		if (world->dirty_active_boxes[p_level].size() > 64u) {
			world->active_lists_full_rebuild[p_level] = true;
			world->dirty_active_boxes[p_level].clear();
		}
	}
}

void VoxelRTGI::world_push_invalidation_boxes(RID p_world, uint32_t p_level, const PackedByteArray &p_boxes_i32_bytes, bool p_mark_skyvis_dirty) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	if (!world->gpu_allocated || p_level > 1u || p_boxes_i32_bytes.is_empty()) {
		return;
	}
	// Each box = 6 int32: min_x, min_y, min_z, max_x_excl, max_y_excl, max_z_excl (in world cell coords).
	constexpr int64_t BOX_STRIDE = 24;
	ERR_FAIL_COND((p_boxes_i32_bytes.size() % BOX_STRIDE) != 0);

	const Vector3i dims = p_level == 0u ? world->config.l0_dims : world->config.l1_dims;
	const Vector3i anchor_cell = p_level == 0u
			? _vgi_anchor_cell(world->frame_params.anchor_l0_m, world->config.l0_cell_size_m)
			: _vgi_anchor_cell(world->frame_params.anchor_l1_m, world->config.l1_cell_size_m);
	uint16_t *masks = world->cpu_edge_masks[p_level].ptr();
	uint8_t *queued = world->cpu_skyvis_queued[p_level].ptrw();
	const int32_t *boxes = reinterpret_cast<const int32_t *>(p_boxes_i32_bytes.ptr());
	const int64_t box_count = p_boxes_i32_bytes.size() / BOX_STRIDE;

	for (int64_t b = 0; b < box_count; b++) {
		const int32_t *bx = boxes + b * 6;
		const int32_t x0 = MAX(bx[0], anchor_cell.x);
		const int32_t y0 = MAX(bx[1], anchor_cell.y);
		const int32_t z0 = MAX(bx[2], anchor_cell.z);
		const int32_t x1 = MIN(bx[3], anchor_cell.x + dims.x);
		const int32_t y1 = MIN(bx[4], anchor_cell.y + dims.y);
		const int32_t z1 = MIN(bx[5], anchor_cell.z + dims.z);
		for (int32_t z = z0; z < z1; z++) {
			for (int32_t y = y0; y < y1; y++) {
				for (int32_t x = x0; x < x1; x++) {
					const Vector3i wc(x, y, z);
					const Vector3i lc = wc - anchor_cell;
					const Vector3i tc = _vgi_world_to_texel(wc, dims);
					const uint64_t flat = _vgi_cell_flat_index(tc, dims);
					const uint16_t m = masks[flat];
					if ((m & VGI_CELL_VALID_BIT) == 0u || (m & VGI_CELL_SOLID_BIT) != 0u) {
						continue;
					}
					// Boost fast_ticks to 7 for rapid EMA convergence (clear invalid flag so previous sky/sh blends smoothly).
					masks[flat] = (m & ~VGI_FAST_TICKS_MASK) | (7u << VGI_FAST_TICKS_SHIFT);
					world->invalidation_count++;

					if (p_mark_skyvis_dirty && queued[flat] == 0u) {
						queued[flat] = 1u;
						const uint32_t p0 = _vgi_pack_logical_work_item(lc, p_level, 0u);
						world->skyvis_pending_items[p_level].push_back(uint64_t(p0) | (uint64_t(UINT32_MAX) << 32));
						if ((m & VGI_SPLIT_MASK_BITS) != 0u) {
							const uint32_t *slot_ptr = world->split_key_to_slot.getptr(_vgi_pack_split_key(wc, p_level));
							if (slot_ptr != nullptr) {
								const uint32_t p1 = _vgi_pack_logical_work_item(lc, p_level, 1u);
								world->skyvis_pending_items[p_level].push_back(uint64_t(p1) | (uint64_t(*slot_ptr) << 32));
							}
						}
					}
				}
			}
		}
	}
	world->skyvis_pending_count = world->skyvis_pending_items[0].size() + world->skyvis_pending_items[1].size();
	world->edge_mask_dirty[p_level] = true;
}

void VoxelRTGI::world_update_local_lights(RID p_world, const PackedByteArray &p_lights_bytes) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	// Record layout matching C# LightRecord (72 bytes):
	// uint64 light_rid_id (0), float pos[3] (8), float radius (20), float color[3] (24), float attenuation (36),
	// float dir[3] (40), float cos_outer (52), float cone_scale (56), float core_radius_m (60), uint32 flags (64), uint32 pad (68) => 72 bytes.
	constexpr int64_t LIGHT_RECORD_STRIDE = 72;
	ERR_FAIL_COND((p_lights_bytes.size() % LIGHT_RECORD_STRIDE) != 0);

	const int64_t count = p_lights_bytes.size() / LIGHT_RECORD_STRIDE;
	world->cpu_lights.resize(uint32_t(count));
	world->light_rid_to_index.clear();
	const uint8_t *ptr = p_lights_bytes.ptr();
	for (int64_t i = 0; i < count; i++) {
		const uint8_t *r = ptr + i * LIGHT_RECORD_STRIDE;
		LightRecord rec;
		memcpy(&rec.light_rid_id, r + 0, 8);
		memcpy(&rec.position_m.x, r + 8, 4);
		memcpy(&rec.position_m.y, r + 12, 4);
		memcpy(&rec.position_m.z, r + 16, 4);
		memcpy(&rec.radius_m, r + 20, 4);
		memcpy(&rec.color.x, r + 24, 4);
		memcpy(&rec.color.y, r + 28, 4);
		memcpy(&rec.color.z, r + 32, 4);
		memcpy(&rec.attenuation, r + 36, 4);
		memcpy(&rec.direction.x, r + 40, 4);
		memcpy(&rec.direction.y, r + 44, 4);
		memcpy(&rec.direction.z, r + 48, 4);
		memcpy(&rec.cos_outer, r + 52, 4);
		memcpy(&rec.cone_scale, r + 56, 4);
		memcpy(&rec.emissive_core_radius_m, r + 60, 4);
		memcpy(&rec.flags, r + 64, 4);
		world->cpu_lights[uint32_t(i)] = rec;
		world->light_rid_to_index.insert(rec.light_rid_id, uint32_t(i));
	}
	world->light_grid_dirty = true;
	world->local_lights_upload_dirty = true;

	// Reconcile per-light visibility bitmask layout; preserve cached entries when only color/flicker changed.
	const float cs = MAX(world->config.l0_cell_size_m, 0.01f);
	const uint32_t max_shadowed = MIN(uint32_t(world->cpu_lights.size()), MIN(world->config.max_shadowed_lights, VGI_MAX_SHADOWED_LIGHTS));

	LocalVector<LightVisCacheEntry> new_cache;
	new_cache.reserve(max_shadowed);
	HashMap<uint64_t, uint32_t> new_map;
	uint32_t running_word_offset = 0u;
	bool layout_changed = false;

	for (uint32_t i = 0; i < max_shadowed; i++) {
		const LightRecord &rec = world->cpu_lights[i];
		if ((rec.flags & 2u) == 0u || new_map.has(rec.light_rid_id)) {
			continue;
		}
		const int32_t cx = int32_t(Math::floor(rec.position_m.x / cs));
		const int32_t cy = int32_t(Math::floor(rec.position_m.y / cs));
		const int32_t cz = int32_t(Math::floor(rec.position_m.z / cs));
		const int32_t rx = CLAMP(int32_t(Math::ceil(rec.radius_m / cs)) + 1, 1, 20);
		const int32_t ry = CLAMP(int32_t(Math::ceil(rec.radius_m / cs)) + 1, 1, 12);

		LightVisCacheEntry entry;
		entry.light_rid_id = rec.light_rid_id;
		entry.cpu_light_index = i;
		entry.position_m = rec.position_m;
		entry.radius_m = rec.radius_m;
		entry.box_min[0] = cx - rx;
		entry.box_min[1] = cy - ry;
		entry.box_min[2] = cz - rx;
		entry.box_dims[0] = rx * 2 + 1;
		entry.box_dims[1] = ry * 2 + 1;
		entry.box_dims[2] = rx * 2 + 1;
		const uint32_t total_cells = uint32_t(entry.box_dims[0]) * uint32_t(entry.box_dims[1]) * uint32_t(entry.box_dims[2]);
		entry.word_count = (total_cells + 15u) / 16u;
		entry.word_offset = running_word_offset;
		entry.flags = 1u | ((rec.flags & 1u) ? 2u : 0u);
		entry.dirty = true;
		entry.ever_baked = false;
		running_word_offset += entry.word_count;

		const uint32_t *old_idx_ptr = world->light_rid_to_vis_meta.getptr(rec.light_rid_id);
		if (old_idx_ptr != nullptr && *old_idx_ptr < world->light_vis_cache.size()) {
			const LightVisCacheEntry &old = world->light_vis_cache[*old_idx_ptr];
			const bool same_layout = old.word_offset == entry.word_offset &&
					old.word_count == entry.word_count &&
					old.box_min[0] == entry.box_min[0] &&
					old.box_min[1] == entry.box_min[1] &&
					old.box_min[2] == entry.box_min[2] &&
					old.box_dims[0] == entry.box_dims[0] &&
					old.box_dims[1] == entry.box_dims[1] &&
					old.box_dims[2] == entry.box_dims[2] &&
					old.flags == entry.flags;
			const bool same_geom = old.position_m.distance_squared_to(entry.position_m) <= 1e-4f &&
					Math::abs(old.radius_m - entry.radius_m) <= 0.05f;
			if (same_layout && same_geom) {
				entry.dirty = old.dirty;
				entry.ever_baked = old.ever_baked;
			} else {
				layout_changed = true;
			}
		} else {
			layout_changed = true;
		}

		const uint32_t meta_idx = new_cache.size();
		new_cache.push_back(entry);
		new_map.insert(rec.light_rid_id, meta_idx);
	}

	if (new_cache.size() != world->light_vis_cache.size()) {
		layout_changed = true;
	}
	world->light_vis_cache = new_cache;
	world->light_rid_to_vis_meta = new_map;
	if (layout_changed) {
		world->light_vis_layout_dirty = true;
	}
}

void VoxelRTGI::world_set_emissive_palette(RID p_world, const PackedByteArray &p_rgba_f32_bytes) {
	WorldState *world = world_owner.get_or_null(p_world);
	ERR_FAIL_NULL(world);
	ERR_FAIL_COND((p_rgba_f32_bytes.size() % 16) != 0 || p_rgba_f32_bytes.size() > 64 * 16);

	world->emissive_palette_data.resize(64 * 4);
	memset(world->emissive_palette_data.ptr(), 0, world->emissive_palette_data.size() * sizeof(float));
	if (!p_rgba_f32_bytes.is_empty()) {
		memcpy(world->emissive_palette_data.ptr(), p_rgba_f32_bytes.ptr(), p_rgba_f32_bytes.size());
	}
	if (world->gpu_allocated && world->emissive_palette_buffer.is_valid()) {
		RD::get_singleton()->buffer_update(world->emissive_palette_buffer, 0, world->emissive_palette_data.size() * sizeof(float), world->emissive_palette_data.ptr());
	}
}

bool VoxelRTGI::is_active_for_viewport(RID p_viewport) const {
	if (!rt_supported.load(std::memory_order_acquire)) {
		return false;
	}
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return false;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	if (world == nullptr) {
		return false;
	}
	return world->config.enabled && world->config.tier != TIER_OFF && !world->force_no_rt_fallback && world->gpu_allocated;
}

bool VoxelRTGI::is_local_light_vis_active_for_viewport(RID p_viewport) const {
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return false;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	return world != nullptr &&
			world->config.enabled &&
			world->config.local_light_shadow_enabled &&
			world->light_vis_gpu_allocated &&
			!world->light_vis_cache.is_empty();
}

uint32_t VoxelRTGI::get_water_prepass_layer_mask_for_viewport(RID p_viewport) const {
	if (!is_active_for_viewport(p_viewport)) {
		return 0u;
	}
	const WorldState *world = world_owner.get_or_null(*viewport_to_world.getptr(p_viewport));
	if (world == nullptr || !world->config.water_reflection_enabled) {
		return 0u;
	}
	return world->config.water_prepass_layer_mask;
}

RID VoxelRTGI::viewport_get_light_occ_texture(RID p_viewport) const {
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return default_mask_3d;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	if (world != nullptr && world->light_occ_3d.is_valid()) {
		return world->light_occ_3d;
	}
	return default_mask_3d;
}

RID VoxelRTGI::viewport_get_view_light_map_buffer(RID p_viewport) const {
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return default_storage_buffer;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	if (world != nullptr && world->view_light_map_buffer.is_valid()) {
		return world->view_light_map_buffer;
	}
	return default_storage_buffer;
}

RID VoxelRTGI::viewport_get_light_vis_meta_buffer(RID p_viewport) const {
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return default_storage_buffer;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	if (world != nullptr && world->light_vis_meta_buffer.is_valid()) {
		return world->light_vis_meta_buffer;
	}
	return default_storage_buffer;
}

RID VoxelRTGI::viewport_get_light_vis_bits_buffer(RID p_viewport) const {
	const RID *w_rid = viewport_to_world.getptr(p_viewport);
	if (w_rid == nullptr) {
		return default_storage_buffer;
	}
	const WorldState *world = world_owner.get_or_null(*w_rid);
	if (world != nullptr && world->light_vis_bits_buffer.is_valid()) {
		return world->light_vis_bits_buffer;
	}
	return default_storage_buffer;
}

RID VoxelRTGI::viewport_get_water_prepass_fb(const Ref<RenderSceneBuffersRD> &p_rb) {
	if (p_rb.is_null() || !p_rb->has_custom_data(RB_SCOPE_VOXEL_RT_GI)) {
		return RID();
	}
	Ref<RenderBuffersVoxelRTGI> rb_vgi = p_rb->get_custom_data(RB_SCOPE_VOXEL_RT_GI);
	return rb_vgi.is_valid() ? rb_vgi->water_fb : RID();
}

RID VoxelRTGI::viewport_get_water_reflection_rd_rid(RID p_viewport) const {
	MutexLock lock(viewport_rd_mutex);
	const RID *r = viewport_to_water_refl_rd.getptr(p_viewport);
	return r != nullptr ? *r : RID();
}

RID VoxelRTGI::viewport_get_debug_rd_rid(RID p_viewport) const {
	MutexLock lock(viewport_rd_mutex);
	const RID *r = viewport_to_debug_rd.getptr(p_viewport);
	return r != nullptr ? *r : RID();
}

void VoxelRTGI::viewport_release_render_buffers(RID p_viewport, const Ref<RenderSceneBuffersRD> &p_rb) {
	if (p_viewport.is_valid()) {
		MutexLock lock(viewport_rd_mutex);
		viewport_to_water_refl_rd.erase(p_viewport);
		viewport_to_debug_rd.erase(p_viewport);
	}
	if (p_rb.is_valid()) {
		if (p_rb->has_custom_data(RB_SCOPE_VOXEL_RT_GI)) {
			Ref<RenderBuffersVoxelRTGI> rb_vgi = p_rb->get_custom_data(RB_SCOPE_VOXEL_RT_GI);
			if (rb_vgi.is_valid()) {
				rb_vgi->release_textures();
			}
			p_rb->set_custom_data(RB_SCOPE_VOXEL_RT_GI, Ref<RenderBufferCustomDataRD>());
			p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI);
			p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI_FG);
		} else {
			p_rb->clear_context(RB_SCOPE_VOXEL_RT_GI_FG);
		}
		if (!p_rb->has_custom_data(RB_SCOPE_GI) && p_rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
			p_rb->clear_context(RB_SCOPE_GI);
		}
	}
}

void VoxelRTGI::process_pre_opaque(const RenderDataRD *p_render_data, const Ref<RenderSceneBuffersRD> &p_rb, RID p_normal_roughness, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count, uint32_t p_cluster_shift, uint32_t p_cluster_width, uint32_t p_cluster_type_size, uint32_t p_max_cluster_div32) {
	ERR_FAIL_NULL(p_render_data);
	ERR_FAIL_NULL(p_render_data->scene_data);
	if (p_rb.is_null() || !is_active_for_viewport(p_render_data->viewport)) {
		return;
	}

	WorldState *world = world_owner.get_or_null(*viewport_to_world.getptr(p_render_data->viewport));
	if (world == nullptr || !world->gpu_allocated) {
		return;
	}

	_rebuild_acceleration_structures(world);
	_sync_primitives_buffer(world);
	_rebuild_light_grid(world);
	_rebuild_active_and_skyvis_lists(world);

	const Size2i screen_size = p_rb->get_internal_size();
	const Size2i half_size(MAX(1, screen_size.x >> 1), MAX(1, screen_size.y >> 1));

	// Ensure half-res RB_TEX_AMBIENT exists in RB_SCOPE_GI so Forward+ Set 1 binding 28 samples it.
	if (!p_rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT) ||
			p_rb->get_texture_format(RB_SCOPE_GI, RB_TEX_AMBIENT).width != uint32_t(half_size.x) ||
			p_rb->get_texture_format(RB_SCOPE_GI, RB_TEX_AMBIENT).height != uint32_t(half_size.y)) {
		p_rb->clear_context(RB_SCOPE_GI);
		const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		RID amb = p_rb->create_texture(RB_SCOPE_GI, RB_TEX_AMBIENT, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, half_size);
		RID refl = p_rb->create_texture(RB_SCOPE_GI, RB_TEX_REFLECTION, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, half_size);
		RD::get_singleton()->texture_clear(amb, Color(0, 0, 0, 0), 0, 1, 0, 1);
		RD::get_singleton()->texture_clear(refl, Color(0, 0, 0, 0), 0, 1, 0, 1);
	}
	RID ambient_out = p_rb->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT);

	Ref<RenderBuffersVoxelRTGI> rb_vgi;
	if (p_rb->has_custom_data(RB_SCOPE_VOXEL_RT_GI)) {
		rb_vgi = p_rb->get_custom_data(RB_SCOPE_VOXEL_RT_GI);
	} else {
		rb_vgi.instantiate();
		p_rb->set_custom_data(RB_SCOPE_VOXEL_RT_GI, rb_vgi);
	}

	const bool need_water = world->config.water_reflection_enabled && world->config.water_prepass_layer_mask != 0u;
	const bool need_debug = (world->debug_mode == DEBUG_HIT_NORMAL || world->debug_mode == DEBUG_HIT_ALBEDO);
	const bool need_final_gather = (world->config.tier >= TIER_HIGH) && world->tlas_valid && (world->debug_mode == DEBUG_NONE);
	const uint32_t sp_tile_size = (world->config.tier >= TIER_ULTRA) ? 6u : 8u;
	rb_vgi->ensure_allocated(p_rb.ptr(), need_water, need_debug, need_final_gather, sp_tile_size);

	{
		MutexLock lock(viewport_rd_mutex);
		if (need_water && rb_vgi->water_refl.is_valid()) {
			viewport_to_water_refl_rd.insert(p_render_data->viewport, rb_vgi->water_refl);
		} else {
			viewport_to_water_refl_rd.erase(p_render_data->viewport);
		}
		if (need_debug && rb_vgi->debug_tex.is_valid()) {
			viewport_to_debug_rd.insert(p_render_data->viewport, rb_vgi->debug_tex);
		} else {
			viewport_to_debug_rd.erase(p_render_data->viewport);
		}
	}

	RD *rd = RD::get_singleton();

	// Update per-frame UBO matching GLSL FVoxelRtGiFrameParams.
	world->frame_counter++;
	const uint32_t skyvis_dispatch = MIN(world->frame_params.skyvis_budget, world->skyvis_pending_count);

	const Transform3D &cam_xf = p_render_data->scene_data->cam_transform;
	Projection correction;
	correction.set_depth_correction(p_render_data->scene_data->flip_y);
	correction.add_jitter_offset(p_render_data->scene_data->taa_jitter);
	Projection proj = correction * p_render_data->scene_data->cam_projection;

	Vector3 sdir = world->frame_params.sun_dir.length_squared() > 1e-6f ? world->frame_params.sun_dir.normalized() : Vector3(0.0f, 1.0f, 0.0f);
	const float cur_sky_luma = 0.5f * (_vgi_luma(world->frame_params.sky_zenith_color.r, world->frame_params.sky_zenith_color.g, world->frame_params.sky_zenith_color.b) + _vgi_luma(world->frame_params.sky_horizon_color.r, world->frame_params.sky_horizon_color.g, world->frame_params.sky_horizon_color.b));
	const float cur_sun_luma = world->frame_params.sun_irradiance_scale * _vgi_luma(world->frame_params.sun_color.r, world->frame_params.sun_color.g, world->frame_params.sun_color.b);
	float cur_light_energy_sum = 0.0f;
	for (uint32_t li = 0u; li < world->cpu_lights.size(); li++) {
		const Vector3 &lc = world->cpu_lights[li].color;
		cur_light_energy_sum += _vgi_luma(lc.x, lc.y, lc.z);
	}

	if (world->has_prev_world_lighting) {
		const float prev_sun_luma = world->prev_world_sun_scale * _vgi_luma(world->prev_world_sun_color.r, world->prev_world_sun_color.g, world->prev_world_sun_color.b);
		const bool major_sun_jump = Math::abs(cur_sun_luma - prev_sun_luma) > MAX(0.30f, MAX(cur_sun_luma, prev_sun_luma) * 0.55f);
		const bool major_sky_jump = Math::abs(cur_sky_luma - world->prev_world_sky_luma) > MAX(0.05f, MAX(cur_sky_luma, world->prev_world_sky_luma) * 0.55f);
		const bool major_dir_jump = (cur_sun_luma > 0.05f || prev_sun_luma > 0.05f) && (world->prev_world_sun_dir.dot(sdir) < 0.94f);
		if (major_sun_jump || major_sky_jump || major_dir_jump) {
			for (int lvl = 0; lvl < 2; lvl++) {
				rd->texture_clear(world->sh_r_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
				rd->texture_clear(world->sh_g_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
				rd->texture_clear(world->sh_b_3d[lvl], Color(0, 0, 0, 0), 0, 1, 0, 1);
			}
			if (world->split_next_slot > 0u && world->split_pool_buffer.is_valid()) {
				const uint32_t split_count = MIN(world->split_next_slot, MAX(256u, world->config.split_pool_capacity));
				LocalVector<RD::Uniform> clear_uniforms;
				clear_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
				clear_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, world->split_pool_buffer));
				uint32_t clear_push[4] = { split_count, 0u, 0u, 0u };
				RID clear_sh = skyvis_shader.version_get_shader(skyvis_version, SKYVIS_VARIANT_CLEAR_SPLIT_SH);
				RID clear_uset = UniformSetCacheRD::get_singleton()->get_cache_vec(clear_sh, 0, clear_uniforms);
				rd->draw_command_begin_label("VoxelRTGI.ClearSplitSH");
				RD::ComputeListID cl = rd->compute_list_begin();
				rd->compute_list_bind_compute_pipeline(cl, skyvis_pipelines[SKYVIS_VARIANT_CLEAR_SPLIT_SH].get_rid());
				rd->compute_list_bind_uniform_set(cl, clear_uset, 0);
				rd->compute_list_set_push_constant(cl, clear_push, sizeof(clear_push));
				rd->compute_list_dispatch_threads(cl, split_count, 1, 1);
				rd->compute_list_end();
				rd->draw_command_end_label();
			}
			world->inject_cursor = 0u;
			rb_vgi->has_history = false;
			world->sh_fast_converge_remaining = MAX(world->sh_fast_converge_remaining, 24u);
		} else {
			const bool mod_sun = Math::abs(cur_sun_luma - prev_sun_luma) > MAX(0.04f, MAX(cur_sun_luma, prev_sun_luma) * 0.12f);
			const bool mod_sky = Math::abs(cur_sky_luma - world->prev_world_sky_luma) > MAX(0.01f, MAX(cur_sky_luma, world->prev_world_sky_luma) * 0.12f);
			const bool mod_lights = (world->prev_light_count != world->cpu_lights.size()) ||
					(Math::abs(cur_light_energy_sum - world->prev_light_energy_sum) > MAX(0.25f, MAX(cur_light_energy_sum, world->prev_light_energy_sum) * 0.20f));
			if (mod_sun || mod_sky || mod_lights) {
				world->sh_fast_converge_remaining = MAX(world->sh_fast_converge_remaining, 12u);
			}
		}
	}
	world->prev_world_sun_dir = sdir;
	world->prev_world_sun_color = world->frame_params.sun_color;
	world->prev_world_sun_scale = world->frame_params.sun_irradiance_scale;
	world->prev_world_sky_luma = cur_sky_luma;
	world->prev_light_count = world->cpu_lights.size();
	world->prev_light_energy_sum = cur_light_energy_sum;
	world->has_prev_world_lighting = true;

	const uint32_t staging_cap = MAX(4096u, world->config.staging_capacity);
	const bool fast_converge = world->sh_fast_converge_remaining > 0u;
	const uint32_t base_budget = fast_converge ? MAX(world->frame_params.inject_budget * 2u, 16384u) : world->frame_params.inject_budget;
	const uint32_t inject_dispatch = ((!world->frame_params.pause_freeze || fast_converge) && world->active_cell_count > 0u)
			? MIN(base_budget, MIN(world->active_cell_count, staging_cap))
			: 0u;

	if (need_final_gather && rb_vgi->has_history) {
		const float max_jump_scene = 25.0f / MAX(world->config.world_to_meters, 1e-4f);
		if (rb_vgi->last_fg_tier != world->config.tier ||
				rb_vgi->last_fg_debug_mode != world->debug_mode ||
				rb_vgi->prev_cam_xf.origin.distance_squared_to(cam_xf.origin) > (max_jump_scene * max_jump_scene) ||
				rb_vgi->prev_cam_xf.basis.get_column(2).dot(cam_xf.basis.get_column(2)) < 0.5f ||
				rb_vgi->prev_sun_scale < 0.0f ||
				rb_vgi->prev_sun_dir.dot(sdir) < 0.995f ||
				Math::abs(rb_vgi->prev_sun_scale - world->frame_params.sun_irradiance_scale) > MAX(0.15f, world->frame_params.sun_irradiance_scale * 0.25f) ||
				rb_vgi->prev_sky_luma < 0.0f ||
				Math::abs(rb_vgi->prev_sky_luma - cur_sky_luma) > MAX(0.02f, cur_sky_luma * 0.25f)) {
			rb_vgi->has_history = false;
		}
	}
	if (!need_final_gather) {
		rb_vgi->has_history = false;
	}

	{
		FrameParamsUBO ubo = {};
		const FrameParams &fp = world->frame_params;
		const Config &cfg = world->config;

		ubo.anchor_l0_m[0] = fp.anchor_l0_m.x;
		ubo.anchor_l0_m[1] = fp.anchor_l0_m.y;
		ubo.anchor_l0_m[2] = fp.anchor_l0_m.z;
		ubo.cell_size_l0_m = cfg.l0_cell_size_m;

		ubo.dims_l0[0] = cfg.l0_dims.x;
		ubo.dims_l0[1] = cfg.l0_dims.y;
		ubo.dims_l0[2] = cfg.l0_dims.z;
		ubo.active_count = world->active_cell_count;

		ubo.anchor_l1_m[0] = fp.anchor_l1_m.x;
		ubo.anchor_l1_m[1] = fp.anchor_l1_m.y;
		ubo.anchor_l1_m[2] = fp.anchor_l1_m.z;
		ubo.cell_size_l1_m = cfg.l1_cell_size_m;

		ubo.dims_l1[0] = cfg.l1_dims.x;
		ubo.dims_l1[1] = cfg.l1_dims.y;
		ubo.dims_l1[2] = cfg.l1_dims.z;
		ubo.split_pool_capacity = cfg.split_pool_capacity;

		ubo.sun_dir[0] = sdir.x;
		ubo.sun_dir[1] = sdir.y;
		ubo.sun_dir[2] = sdir.z;
		ubo.sun_irradiance_scale = fp.sun_irradiance_scale;

		ubo.sun_color[0] = fp.sun_color.r;
		ubo.sun_color[1] = fp.sun_color.g;
		ubo.sun_color[2] = fp.sun_color.b;
		ubo.frame_counter = world->frame_counter;

		ubo.sky_zenith_color[0] = fp.sky_zenith_color.r;
		ubo.sky_zenith_color[1] = fp.sky_zenith_color.g;
		ubo.sky_zenith_color[2] = fp.sky_zenith_color.b;
		ubo.indirect_saturation_limit = cfg.indirect_saturation_limit;

		ubo.sky_horizon_color[0] = fp.sky_horizon_color.r;
		ubo.sky_horizon_color[1] = fp.sky_horizon_color.g;
		ubo.sky_horizon_color[2] = fp.sky_horizon_color.b;
		ubo.min_indoor_ambient = cfg.min_indoor_ambient;

		ubo.fixed_debug_color[0] = world->fixed_debug_color.r;
		ubo.fixed_debug_color[1] = world->fixed_debug_color.g;
		ubo.fixed_debug_color[2] = world->fixed_debug_color.b;
		ubo.debug_mode = world->debug_mode;

		ubo.camera_world_pos_and_flags[0] = cam_xf.origin.x;
		ubo.camera_world_pos_and_flags[1] = cam_xf.origin.y;
		ubo.camera_world_pos_and_flags[2] = cam_xf.origin.z;
		uint32_t cam_flags = 0u;
		if (world->tlas_valid) {
			cam_flags |= (1u << 3u);
		}
		if (rb_vgi->has_history) {
			cam_flags |= (1u << 4u);
		}
		if (need_final_gather) {
			cam_flags |= (1u << 5u);
		}
		if (cfg.tier >= TIER_ULTRA) {
			cam_flags |= (1u << 6u);
		}
		memcpy(&ubo.camera_world_pos_and_flags[3], &cam_flags, 4);

		_store_transform_mat4(cam_xf, ubo.view_to_world);
		_store_projection_mat4(proj.inverse(), ubo.inv_projection);
		_store_transform_mat4(cam_xf.affine_inverse(), ubo.world_to_view);
		_store_projection_mat4(proj, ubo.projection);

		const Transform3D &prev_xf = rb_vgi->has_history ? rb_vgi->prev_cam_xf : cam_xf;
		const Projection &prev_proj_ref = rb_vgi->has_history ? rb_vgi->prev_proj : proj;
		_store_transform_mat4(prev_xf.affine_inverse(), ubo.prev_world_to_view);
		_store_projection_mat4(prev_proj_ref, ubo.prev_projection);

		ubo.screen_size[0] = screen_size.x;
		ubo.screen_size[1] = screen_size.y;
		ubo.half_size[0] = half_size.x;
		ubo.half_size[1] = half_size.y;

		ubo.light_count = world->cpu_lights.size();
		ubo.max_shadowed_lights = cfg.max_shadowed_lights;
		ubo.staging_capacity = cfg.staging_capacity;
		ubo.invalidation_count = world->invalidation_count;

		ubo.light_grid_origin_m[0] = world->light_grid_origin_m.x;
		ubo.light_grid_origin_m[1] = world->light_grid_origin_m.y;
		ubo.light_grid_origin_m[2] = world->light_grid_origin_m.z;
		ubo.light_grid_cell_size_m = world->light_grid_cell_size_m;

		ubo.light_grid_dims[0] = world->light_grid_dims.x;
		ubo.light_grid_dims[1] = world->light_grid_dims.y;
		ubo.light_grid_dims[2] = world->light_grid_dims.z;
		ubo.inject_start_index = world->inject_cursor;

		ubo.inject_count = inject_dispatch;
		ubo.skyvis_count = skyvis_dispatch;
		ubo.cluster_shift = p_cluster_shift;
		ubo.cluster_width = p_cluster_width;

		ubo.cluster_type_size = p_cluster_type_size;
		ubo.max_cluster_element_div32 = p_max_cluster_div32;
		ubo.z_near = p_render_data->scene_data->z_near;
		ubo.z_far = p_render_data->scene_data->z_far;

		const float ema = CLAMP(fast_converge ? MAX(fp.sun_bounce_ema, 0.70f) : fp.sun_bounce_ema, 0.02f, 1.0f);
		memcpy(&ubo.sun_bounce_ema_bits, &ema, 4);
		ubo.local_light_shadow_mask_bits = 0xFFFFFFFFu;
		ubo.water_reflection_intensity = cfg.water_reflection_intensity;
		ubo.world_to_meters = cfg.world_to_meters;

		RD::get_singleton()->buffer_update(world->frame_params_ubo, 0, sizeof(FrameParamsUBO), &ubo);
	}

	_dispatch_skyvis_and_inject(world, inject_dispatch);
	if (fast_converge && inject_dispatch > 0u) {
		world->sh_fast_converge_remaining--;
	}

	_update_and_dispatch_local_light_vis(world, p_light_storage, p_omni_count, p_spot_count);

	RID depth_tex = p_rb->get_depth_texture();
	if (depth_tex.is_null() || p_normal_roughness.is_null()) {
		return;
	}

	// Pass 1: Resolve half-res indirect irradiance -> RB_TEX_AMBIENT.
	if (need_final_gather && rb_vgi->gi_raw.is_valid() && rb_vgi->probe_rad[0].is_valid()) {
		const uint32_t cur = rb_vgi->history_ping & 1u;
		const uint32_t prev = 1u - cur;
		const uint32_t ts = rb_vgi->sp_tile_size;
		const uint32_t ux = uint32_t(rb_vgi->sp_uniform_grid.x);
		const uint32_t uy = uint32_t(rb_vgi->sp_uniform_grid.y);
		const uint32_t adaptive_rows = rb_vgi->sp_adaptive_rows;
		const uint32_t atlas_h = uy + adaptive_rows;

		RID inst_meta_buf = world->instance_meta_buffer.is_valid() ? world->instance_meta_buffer : default_storage_buffer;
		RID prim_buf = world->primitive_buffer.is_valid() ? world->primitive_buffer : default_storage_buffer;
		RID light_buf = world->local_lights_buffer.is_valid() ? world->local_lights_buffer : default_storage_buffer;
		RID light_grid_buf = world->light_grid_buffer.is_valid() ? world->light_grid_buffer : default_storage_buffer;

		{
			uint32_t zeros[4] = { 0u, 0u, 0u, 0u };
			rd->buffer_update(rb_vgi->adaptive_counter_buf, 0, sizeof(zeros), zeros);
		}

		// Pass 1A: Place uniform screen probes (1 per tile with 8-frame jitter).
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_normal_roughness));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, rb_vgi->probe_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, rb_vgi->probe_norm));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 6, rb_vgi->probe_screen_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, rb_vgi->tile_adaptive));

			uint32_t push[4] = { ts, ux, uy, 0u };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_PLACE_UNIFORM);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbePlaceUniform");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_PLACE_UNIFORM].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, ux, uy, 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1B: Place adaptive screen probes at depth/normal discontinuities.
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_normal_roughness));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, rb_vgi->probe_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, rb_vgi->probe_norm));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 6, rb_vgi->probe_screen_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, rb_vgi->tile_adaptive));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, rb_vgi->adaptive_counter_buf));

			uint32_t push[4] = { ts, ux, uy, adaptive_rows };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_PLACE_ADAPTIVE);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbePlaceAdaptive");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_PLACE_ADAPTIVE].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, ux, uy, 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1C: Trace 8x8 = 64 world-space octahedral rays per probe against TLAS.
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 1, world->tlas));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inst_meta_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, prim_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, world->emissive_palette_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 5, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, world->edge_mask_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 7, world->edge_mask_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, world->sky_vis_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, world->sky_vis_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, world->sh_r_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 11, world->sh_g_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 12, world->sh_b_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 13, world->sh_r_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 14, world->sh_g_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 15, world->sh_b_3d[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 16, world->split_lookup_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 17, world->split_pool_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 18, light_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 19, light_grid_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 20, rb_vgi->probe_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 21, rb_vgi->probe_norm));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 22, rb_vgi->adaptive_counter_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 23, rb_vgi->probe_rad[0]));

			uint32_t push[4] = { ts, ux, uy, world->split_lookup_mask };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_TRACE);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbeTrace");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_TRACE].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch(cl, ux, atlas_h, 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1D: 3-pass probe-space hit-angle spatial filter (rad[0] -> rad[1] -> rad[0] -> rad[1]).
		{
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_FILTER);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbeFilter");
			for (uint32_t pass = 0u; pass < 3u; pass++) {
				RID rad_in = ((pass & 1u) == 0u) ? rb_vgi->probe_rad[0] : rb_vgi->probe_rad[1];
				RID rad_out = ((pass & 1u) == 0u) ? rb_vgi->probe_rad[1] : rb_vgi->probe_rad[0];

				LocalVector<RD::Uniform> uniforms;
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, rad_in));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, rb_vgi->probe_pos));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, rb_vgi->probe_norm));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, rb_vgi->probe_screen_pos));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 5, nearest_clamp_sampler));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, rb_vgi->adaptive_counter_buf));
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, rad_out));

				uint32_t push[4] = { ts, ux, uy, pass };
				RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
				RD::ComputeListID cl = rd->compute_list_begin();
				rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_FILTER].get_rid());
				rd->compute_list_bind_uniform_set(cl, uset, 0);
				rd->compute_list_set_push_constant(cl, push, sizeof(push));
				rd->compute_list_dispatch(cl, ux, atlas_h, 1u);
				rd->compute_list_end();
			}
			rd->draw_command_end_label();
		}

		// Pass 1E: Convert filtered probe radiance into 6x6 (+1px wrapped border) irradiance octahedron (rad[1] -> rad[0]).
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, rb_vgi->probe_rad[1]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, rb_vgi->probe_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, rb_vgi->adaptive_counter_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, rb_vgi->probe_rad[0]));

			uint32_t push[4] = { ts, ux, uy, 0u };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_CONVERT_IRR);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbeConvertIrr");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_CONVERT_IRR].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch(cl, ux, atlas_h, 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1F: Half-res screen-space ShortRangeAO + bent normal.
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_normal_roughness));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, rb_vgi->gi_short_ao));

			const uint32_t slices = (world->config.tier >= TIER_ULTRA) ? 3u : 2u;
			uint32_t push[4] = { ts, ux, uy, slices };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_SHORT_RANGE_AO);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ShortRangeAO");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_SHORT_RANGE_AO].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1G: Half-res pixel integration from surrounding probes' irradiance octahedra + ShortRangeAO -> gi_raw + gbuf[cur].
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_normal_roughness));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, rb_vgi->probe_rad[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, rb_vgi->probe_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, rb_vgi->probe_norm));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, rb_vgi->probe_screen_pos));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 7, rb_vgi->tile_adaptive));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, rb_vgi->gi_short_ao));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, world->edge_mask_3d[0]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 10, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 11, linear_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 12, rb_vgi->gi_raw));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 13, rb_vgi->gi_history_gbuf[cur]));

			uint32_t push[4] = { ts, ux, uy, atlas_h };
			RID shader_rd = screen_probe_shader.version_get_shader(screen_probe_version, SP_VARIANT_INTEGRATE);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.ScreenProbeIntegrate");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, screen_probe_pipelines[SP_VARIANT_INTEGRATE].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1H: Plane-distance temporal reprojection & accumulation -> gi_history[cur].
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, rb_vgi->gi_history_gbuf[cur]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, rb_vgi->gi_raw));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, rb_vgi->gi_history[prev]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, rb_vgi->gi_history_gbuf[prev]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 6, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 7, rb_vgi->gi_history[cur]));

			uint32_t push[4] = { rb_vgi->has_history ? 1u : 0u, 0u, 0u, 0u };
			RID shader_rd = resolve_shader.version_get_shader(resolve_version, RESOLVE_VARIANT_TEMPORAL);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.TemporalAccum");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, resolve_pipelines[RESOLVE_VARIANT_TEMPORAL].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		// Pass 1I: Single-pass lightweight Reinhard-weighted plane-distance spatial polish -> RB_TEX_AMBIENT.
		{
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, rb_vgi->gi_history[cur]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, rb_vgi->gi_history_gbuf[cur]));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, ambient_out));

			uint32_t push[4] = { 1u, 1u, 0u, 0u };
			RID shader_rd = resolve_shader.version_get_shader(resolve_version, RESOLVE_VARIANT_ATROUS);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.SpatialPolish");
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, resolve_pipelines[RESOLVE_VARIANT_ATROUS].get_rid());
			rd->compute_list_bind_uniform_set(cl, uset, 0);
			rd->compute_list_set_push_constant(cl, push, sizeof(push));
			rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
			rd->compute_list_end();
			rd->draw_command_end_label();
		}

		rb_vgi->prev_cam_xf = cam_xf;
		rb_vgi->prev_proj = proj;
		rb_vgi->prev_sun_dir = sdir;
		rb_vgi->prev_sun_scale = world->frame_params.sun_irradiance_scale;
		rb_vgi->prev_sky_luma = cur_sky_luma;
		rb_vgi->last_fg_tier = world->config.tier;
		rb_vgi->last_fg_debug_mode = world->debug_mode;
		rb_vgi->has_history = true;
		rb_vgi->history_ping = prev;
	} else {
		LocalVector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, depth_tex));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_normal_roughness));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, nearest_clamp_sampler));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, world->edge_mask_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, world->edge_mask_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, world->sky_vis_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 7, world->sky_vis_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, world->sh_r_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, world->sh_g_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, world->sh_b_3d[0]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 11, world->sh_r_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 12, world->sh_g_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 13, world->sh_b_3d[1]));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 14, world->split_lookup_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 15, world->split_pool_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 16, ambient_out));

		uint32_t push[4] = { world->split_lookup_mask, 0u, 0u, 0u };
		RID shader_rd = resolve_shader.version_get_shader(resolve_version, RESOLVE_VARIANT_AMBIENT);
		RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
		rd->draw_command_begin_label("VoxelRTGI.ResolveAmbient");
		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, resolve_pipelines[RESOLVE_VARIANT_AMBIENT].get_rid());
		rd->compute_list_bind_uniform_set(cl, uset, 0);
		rd->compute_list_set_push_constant(cl, push, sizeof(push));
		rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
		rd->compute_list_end();
		rd->draw_command_end_label();
	}

	// Pass 2 (Debug / Phase 0A): Primary RT hit normal or albedo view.
	if (need_debug && rb_vgi->debug_tex.is_valid()) {
		RID inst_meta_buf = world->instance_meta_buffer.is_valid() ? world->instance_meta_buffer : default_storage_buffer;
		RID prim_buf = world->primitive_buffer.is_valid() ? world->primitive_buffer : default_storage_buffer;

		LocalVector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 1, world->tlas));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inst_meta_buf));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, prim_buf));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, world->emissive_palette_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, rb_vgi->debug_tex));

		RID shader_rd = resolve_shader.version_get_shader(resolve_version, RESOLVE_VARIANT_DEBUG_HIT);
		RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
		rd->draw_command_begin_label("VoxelRTGI.DebugHit");
		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, resolve_pipelines[RESOLVE_VARIANT_DEBUG_HIT].get_rid());
		rd->compute_list_bind_uniform_set(cl, uset, 0);
		rd->compute_list_dispatch_threads(cl, uint32_t(half_size.x), uint32_t(half_size.y), 1u);
		rd->compute_list_end();
		rd->draw_command_end_label();
	}
}

void VoxelRTGI::_update_and_dispatch_local_light_vis(WorldState *p_world, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count) {
	if (p_world == nullptr || !p_world->light_vis_gpu_allocated || !p_world->config.enabled || !p_world->config.local_light_shadow_enabled) {
		return;
	}
	_ensure_light_vis_shader();
	if (!light_vis_shader_initialized) {
		return;
	}

	RD *rd = RD::get_singleton();
	if (p_world->light_occ_dirty && p_world->light_occ_3d.is_valid()) {
		const size_t byte_count = size_t(p_world->cpu_light_occ_masks.size()) * sizeof(uint16_t);
		Vector<uint8_t> upload_bytes;
		if (byte_count > 0) {
			upload_bytes.resize(int64_t(byte_count));
			memcpy(upload_bytes.ptrw(), p_world->cpu_light_occ_masks.ptr(), byte_count);
		}
		rd->texture_update(p_world->light_occ_3d, 0, upload_bytes);
		p_world->light_occ_dirty = false;
	}

	_upload_local_lights_buffer(p_world);

	const uint32_t meta_count = p_world->light_vis_cache.size();
	if (p_world->light_vis_layout_dirty || p_world->light_vis_meta_buffer.is_null() || p_world->light_vis_bits_buffer.is_null()) {
		uint32_t total_words = 0u;
		LocalVector<GPULightVisMeta> metas;
		metas.resize(MAX(meta_count, 1u));
		if (meta_count == 0u) {
			memset(metas.ptr(), 0, sizeof(GPULightVisMeta));
			metas[0].word_offset = UINT32_MAX;
		} else {
			for (uint32_t i = 0; i < meta_count; i++) {
				const LightVisCacheEntry &e = p_world->light_vis_cache[i];
				GPULightVisMeta &m = metas[i];
				m.box_min[0] = e.box_min[0];
				m.box_min[1] = e.box_min[1];
				m.box_min[2] = e.box_min[2];
				m.word_offset = e.word_offset;
				m.box_dims[0] = e.box_dims[0];
				m.box_dims[1] = e.box_dims[1];
				m.box_dims[2] = e.box_dims[2];
				m.flags = e.flags;
				total_words += e.word_count;
			}
		}

		_vgi_ensure_storage_buffer<GPULightVisMeta>(p_world->light_vis_meta_buffer, p_world->light_vis_meta_capacity, MAX(meta_count, 1u));
		rd->buffer_update(p_world->light_vis_meta_buffer, 0, metas.size() * uint32_t(sizeof(GPULightVisMeta)), metas.ptr());

		const uint32_t needed_words = MAX(total_words, 64u);
		const bool bits_reallocated = p_world->light_vis_bits_buffer.is_null() || needed_words > p_world->light_vis_bits_capacity;
		if (bits_reallocated) {
			_vgi_free_rid(p_world->light_vis_bits_buffer);
			p_world->light_vis_bits_capacity = _vgi_next_pow2(needed_words);
			Vector<uint8_t> init_ones;
			init_ones.resize(int64_t(p_world->light_vis_bits_capacity) * 4);
			memset(init_ones.ptrw(), 0xFF, init_ones.size());
			p_world->light_vis_bits_buffer = rd->storage_buffer_create(uint32_t(init_ones.size()), init_ones);
			for (uint32_t i = 0; i < meta_count; i++) {
				p_world->light_vis_cache[i].dirty = true;
				p_world->light_vis_cache[i].ever_baked = false;
			}
		}
		p_world->light_vis_layout_dirty = false;
	}

	if (meta_count > 0u) {
		constexpr uint32_t MAX_BAKE_PER_FRAME = 64u;
		uint32_t dirty_indices[MAX_BAKE_PER_FRAME];
		uint32_t dirty_count = 0u;
		for (uint32_t i = 0; i < meta_count && dirty_count < MAX_BAKE_PER_FRAME; i++) {
			if (p_world->light_vis_cache[i].dirty && p_world->light_vis_cache[i].word_count > 0u) {
				dirty_indices[dirty_count++] = i;
			}
		}
		if (dirty_count > 0u) {
			RID light_buf = p_world->local_lights_buffer.is_valid() ? p_world->local_lights_buffer : default_storage_buffer;
			LocalVector<RD::Uniform> uniforms;
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, p_world->frame_params_ubo));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, p_world->light_occ_3d));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 2, nearest_clamp_sampler));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, light_buf));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_world->light_vis_meta_buffer));
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_world->light_vis_bits_buffer));

			RID shader_rd = light_vis_shader.version_get_shader(light_vis_version, 0);
			RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);
			rd->draw_command_begin_label("VoxelRTGI.LocalLightVisBake");
			for (uint32_t d = 0; d < dirty_count; d++) {
				const uint32_t meta_idx = dirty_indices[d];
				LightVisCacheEntry &e = p_world->light_vis_cache[meta_idx];
				uint32_t push[4] = { meta_idx, e.cpu_light_index, e.word_count, 0u };
				RD::ComputeListID cl = rd->compute_list_begin();
				rd->compute_list_bind_compute_pipeline(cl, light_vis_pipeline.get_rid());
				rd->compute_list_bind_uniform_set(cl, uset, 0);
				rd->compute_list_set_push_constant(cl, push, sizeof(push));
				rd->compute_list_dispatch_threads(cl, e.word_count, 1u, 1u);
				rd->compute_list_end();
				e.dirty = false;
				e.ever_baked = true;
			}
			rd->draw_command_end_label();
		}
	}

	// Update view_light_map_buffer (12 uint header + Forward+ cluster light -> meta_idx mapping).
	const uint32_t total_entries = p_omni_count + p_spot_count;
	const uint32_t needed_u32 = 12u + MAX(total_entries, 1u);
	_vgi_ensure_storage_buffer<uint32_t>(p_world->view_light_map_buffer, p_world->view_light_map_capacity, needed_u32);
	LocalVector<uint32_t> map_data;
	map_data.resize(needed_u32);
	map_data[0] = p_omni_count;
	map_data[1] = p_spot_count;
	map_data[2] = p_world->config.local_light_shadow_soft_blend ? 1u : 0u;
	map_data[3] = meta_count;

	const float cs_l0 = MAX(p_world->config.l0_cell_size_m, 0.01f);
	const Vector3i anchor_cell = _vgi_anchor_cell(p_world->frame_params.anchor_l0_m, cs_l0);
	const Vector3 aligned_anchor_m = Vector3(anchor_cell) * cs_l0;
	memcpy(&map_data[4], &aligned_anchor_m.x, 4);
	memcpy(&map_data[5], &aligned_anchor_m.y, 4);
	memcpy(&map_data[6], &aligned_anchor_m.z, 4);
	memcpy(&map_data[7], &cs_l0, 4);
	memcpy(&map_data[8], &p_world->config.l0_dims.x, 4);
	memcpy(&map_data[9], &p_world->config.l0_dims.y, 4);
	memcpy(&map_data[10], &p_world->config.l0_dims.z, 4);
	memcpy(&map_data[11], &p_world->config.world_to_meters, 4);

	for (uint32_t i = 0; i < p_omni_count; i++) {
		uint32_t mapped = 0xFFFFFFFFu;
		if (p_light_storage != nullptr) {
			const RID base_rid = p_light_storage->get_sorted_omni_light_base_rid(i);
			const uint32_t *m_ptr = base_rid.is_valid() ? p_world->light_rid_to_vis_meta.getptr(base_rid.get_id()) : nullptr;
			if (m_ptr != nullptr && *m_ptr < meta_count && p_world->light_vis_cache[*m_ptr].ever_baked) {
				mapped = *m_ptr;
			}
		}
		map_data[12u + i] = mapped;
	}
	for (uint32_t i = 0; i < p_spot_count; i++) {
		uint32_t mapped = 0xFFFFFFFFu;
		if (p_light_storage != nullptr) {
			const RID base_rid = p_light_storage->get_sorted_spot_light_base_rid(i);
			const uint32_t *m_ptr = base_rid.is_valid() ? p_world->light_rid_to_vis_meta.getptr(base_rid.get_id()) : nullptr;
			if (m_ptr != nullptr && *m_ptr < meta_count && p_world->light_vis_cache[*m_ptr].ever_baked) {
				mapped = *m_ptr;
			}
		}
		map_data[12u + p_omni_count + i] = mapped;
	}
	if (total_entries == 0u) {
		map_data[12] = 0xFFFFFFFFu;
	}
	rd->buffer_update(p_world->view_light_map_buffer, 0, needed_u32 * uint32_t(sizeof(uint32_t)), map_data.ptr());
}

void VoxelRTGI::process_local_light_vis_only(const RenderDataRD *p_render_data, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count) {
	ERR_FAIL_NULL(p_render_data);
	if (!is_local_light_vis_active_for_viewport(p_render_data->viewport)) {
		return;
	}
	WorldState *world = world_owner.get_or_null(*viewport_to_world.getptr(p_render_data->viewport));
	if (world == nullptr || !world->light_vis_gpu_allocated) {
		return;
	}

	FrameParamsUBO ubo = {};
	const FrameParams &fp = world->frame_params;
	const Config &cfg = world->config;
	ubo.anchor_l0_m[0] = fp.anchor_l0_m.x;
	ubo.anchor_l0_m[1] = fp.anchor_l0_m.y;
	ubo.anchor_l0_m[2] = fp.anchor_l0_m.z;
	ubo.cell_size_l0_m = cfg.l0_cell_size_m;
	ubo.dims_l0[0] = cfg.l0_dims.x;
	ubo.dims_l0[1] = cfg.l0_dims.y;
	ubo.dims_l0[2] = cfg.l0_dims.z;
	ubo.light_count = world->cpu_lights.size();
	ubo.max_shadowed_lights = cfg.max_shadowed_lights;
	ubo.world_to_meters = cfg.world_to_meters;
	RD::get_singleton()->buffer_update(world->frame_params_ubo, 0, sizeof(FrameParamsUBO), &ubo);

	_update_and_dispatch_local_light_vis(world, p_light_storage, p_omni_count, p_spot_count);
}

void VoxelRTGI::process_water_reflection(const RenderDataRD *p_render_data, const Ref<RenderSceneBuffersRD> &p_rb) {
	ERR_FAIL_NULL(p_render_data);
	if (p_rb.is_null() || !is_active_for_viewport(p_render_data->viewport)) {
		return;
	}
	if (!p_rb->has_custom_data(RB_SCOPE_VOXEL_RT_GI)) {
		return;
	}
	Ref<RenderBuffersVoxelRTGI> rb_vgi = p_rb->get_custom_data(RB_SCOPE_VOXEL_RT_GI);
	if (rb_vgi.is_null() || rb_vgi->water_depth.is_null() || rb_vgi->water_nr.is_null() || rb_vgi->water_refl.is_null()) {
		return;
	}

	WorldState *world = world_owner.get_or_null(*viewport_to_world.getptr(p_render_data->viewport));
	if (world == nullptr || !world->gpu_allocated || !world->config.water_reflection_enabled) {
		return;
	}

	RID scene_color = p_rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR) ? p_rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_COLOR) : TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	RID scene_depth = p_rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH) ? p_rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH) : p_rb->get_depth_texture();

	RID inst_meta_buf = world->instance_meta_buffer.is_valid() ? world->instance_meta_buffer : default_storage_buffer;
	RID prim_buf = world->primitive_buffer.is_valid() ? world->primitive_buffer : default_storage_buffer;
	RID light_buf = world->local_lights_buffer.is_valid() ? world->local_lights_buffer : default_storage_buffer;

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, world->frame_params_ubo));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 1, world->tlas));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inst_meta_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, prim_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, world->emissive_palette_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, world->edge_mask_3d[0]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, world->edge_mask_3d[1]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 7, world->sky_vis_3d[0]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 8, world->sky_vis_3d[1]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 9, world->sh_r_3d[0]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 10, world->sh_g_3d[0]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 11, world->sh_b_3d[0]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 12, world->sh_r_3d[1]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 13, world->sh_g_3d[1]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 14, world->sh_b_3d[1]));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 15, world->split_lookup_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 16, world->split_pool_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 17, light_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 18, rb_vgi->water_depth));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 19, rb_vgi->water_nr));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 20, scene_color));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 21, scene_depth));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 22, linear_clamp_sampler));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 23, nearest_clamp_sampler));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 24, rb_vgi->water_refl));

	uint32_t push[4] = { world->split_lookup_mask, 0u, 0u, 0u };
	RID shader_rd = water_refl_shader.version_get_shader(water_refl_version, 0);
	RID uset = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 0, uniforms);

	RD *rd = RD::get_singleton();
	rd->draw_command_begin_label("VoxelRTGI.WaterRefl");
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, water_refl_pipeline.get_rid());
	rd->compute_list_bind_uniform_set(cl, uset, 0);
	rd->compute_list_set_push_constant(cl, push, sizeof(push));
	rd->compute_list_dispatch_threads(cl, uint32_t(rb_vgi->half_size.x), uint32_t(rb_vgi->half_size.y), 1u);
	rd->compute_list_end();
	rd->draw_command_end_label();

	{
		MutexLock lock(viewport_rd_mutex);
		viewport_to_water_refl_rd.insert(p_render_data->viewport, rb_vgi->water_refl);
	}
}
