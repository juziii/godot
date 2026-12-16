/**************************************************************************/
/*  voxel_rt_gi.h                                                         */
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

#pragma once

#include "core/math/transform_3d.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid_owner.h"

#include <atomic>
#include "servers/rendering/renderer_rd/pipeline_deferred_rd.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_inject.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_light_vis.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_resolve.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_screen_probe.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_skyvis.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/voxel_rt_gi_water_refl.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_buffer_custom_data_rd.h"
#include "servers/rendering/rendering_device.h"

#define RB_SCOPE_VOXEL_RT_GI SNAME("voxel_rt_gi")
#define RB_SCOPE_VOXEL_RT_GI_FG SNAME("voxel_rt_gi_fg")
#define RB_TEX_VGI_WATER_DEPTH SNAME("vgi_water_depth")
#define RB_TEX_VGI_WATER_NR SNAME("vgi_water_nr")
#define RB_TEX_VGI_WATER_REFL SNAME("vgi_water_refl")
#define RB_TEX_VGI_DEBUG SNAME("vgi_debug")
#define RB_TEX_VGI_GI_RAW SNAME("vgi_gi_raw")
#define RB_TEX_VGI_GI_HIST0 SNAME("vgi_gi_hist0")
#define RB_TEX_VGI_GI_HIST1 SNAME("vgi_gi_hist1")
#define RB_TEX_VGI_GI_GBUF0 SNAME("vgi_gi_gbuf0")
#define RB_TEX_VGI_GI_GBUF1 SNAME("vgi_gi_gbuf1")
#define RB_TEX_VGI_SP_RAD0 SNAME("vgi_sp_rad0")
#define RB_TEX_VGI_SP_RAD1 SNAME("vgi_sp_rad1")
#define RB_TEX_VGI_SP_POS SNAME("vgi_sp_pos")
#define RB_TEX_VGI_SP_NORM SNAME("vgi_sp_norm")
#define RB_TEX_VGI_SP_SCREEN_POS SNAME("vgi_sp_screen_pos")
#define RB_TEX_VGI_SP_TILE_ADAPTIVE SNAME("vgi_sp_tile_adaptive")
#define RB_TEX_VGI_SHORT_AO SNAME("vgi_short_ao")

class RenderDataRD;
class RenderSceneBuffersRD;

namespace RendererRD {

class LightStorage;

class VoxelRTGI {
public:
	enum Tier : uint32_t {
		TIER_OFF = 0,
		TIER_LOW = 1,
		TIER_MEDIUM = 2,
		TIER_HIGH = 3,
		TIER_ULTRA = 4,
	};

	enum DebugMode : uint32_t {
		DEBUG_NONE = 0,
		DEBUG_HIT_NORMAL = 1,
		DEBUG_EDGE_MASK = 2,
		DEBUG_HIT_ALBEDO = 3,
		DEBUG_FIXED_COLOR = 7,
	};

	struct Config {
		bool enabled = false;
		uint32_t tier = TIER_MEDIUM;
		Vector3i l0_dims = Vector3i(128, 48, 128);
		Vector3i l1_dims = Vector3i(128, 32, 128);
		float l0_cell_size_m = 1.0f;
		float l1_cell_size_m = 2.0f;
		float world_to_meters = 0.01f;
		uint32_t max_shadowed_lights = 32;
		uint32_t split_pool_capacity = 16384;
		uint32_t staging_capacity = 65536;
		bool water_reflection_enabled = true;
		bool local_light_shadow_enabled = true;
		bool local_light_shadow_soft_blend = true;
		float water_reflection_intensity = 1.0f;
		float indirect_saturation_limit = 1.35f;
		float min_indoor_ambient = 0.01f;
		uint32_t water_prepass_layer_mask = 0;
	};

	struct FrameParams {
		Vector3 anchor_l0_m;
		Vector3 anchor_l1_m;
		Vector3 sun_dir = Vector3(0.0f, 1.0f, 0.0f);
		Color sun_color = Color(1.0f, 1.0f, 1.0f);
		float sun_irradiance_scale = 1.0f;
		Color sky_zenith_color = Color(0.25f, 0.45f, 0.85f);
		Color sky_horizon_color = Color(0.55f, 0.70f, 0.90f);
		float sun_bounce_ema = 0.25f;
		uint32_t inject_budget = 4096;
		uint32_t skyvis_budget = 8192;
		bool pause_freeze = false;
	};

	struct PackedPrimitive {
		uint32_t albedo_flags = 0;
		uint32_t normal_back = 0;
	};

	struct DynamicInstanceRecord {
		uint64_t instance_id = 0;
		uint64_t asset_key = 0;
		Transform3D transform_m;
		uint32_t packed_albedo_flags = 0;
		uint32_t flags = 0;
	};

	struct LightRecord {
		uint64_t light_rid_id = 0;
		Vector3 position_m;
		float radius_m = 1.0f;
		Vector3 color;
		float attenuation = 2.0f;
		Vector3 direction = Vector3(0.0f, 0.0f, -1.0f);
		float cos_outer = -1.0f;
		float cone_scale = 0.0f;
		float emissive_core_radius_m = 0.0f;
		uint32_t flags = 0;
	};

	// Matches GLSL FVoxelRtGiFrameParams (std140).
	struct alignas(16) FrameParamsUBO {
		float anchor_l0_m[3];
		float cell_size_l0_m;

		int32_t dims_l0[3];
		uint32_t active_count;

		float anchor_l1_m[3];
		float cell_size_l1_m;

		int32_t dims_l1[3];
		uint32_t split_pool_capacity;

		float sun_dir[3];
		float sun_irradiance_scale;

		float sun_color[3];
		uint32_t frame_counter;

		float sky_zenith_color[3];
		float indirect_saturation_limit;

		float sky_horizon_color[3];
		float min_indoor_ambient;

		float fixed_debug_color[3];
		uint32_t debug_mode;

		float camera_world_pos_and_flags[4];

		float view_to_world[16];
		float inv_projection[16];
		float world_to_view[16];
		float projection[16];

		int32_t screen_size[2];
		int32_t half_size[2];

		uint32_t light_count;
		uint32_t max_shadowed_lights;
		uint32_t staging_capacity;
		uint32_t invalidation_count;

		float light_grid_origin_m[3];
		float light_grid_cell_size_m;

		int32_t light_grid_dims[3];
		uint32_t inject_start_index;

		uint32_t inject_count;
		uint32_t skyvis_count;
		uint32_t cluster_shift;
		uint32_t cluster_width;

		uint32_t cluster_type_size;
		uint32_t max_cluster_element_div32;
		float z_near;
		float z_far;

		uint32_t sun_bounce_ema_bits;
		uint32_t local_light_shadow_mask_bits;
		float water_reflection_intensity;
		float world_to_meters;

		float prev_world_to_view[16];
		float prev_projection[16];
	};

	struct alignas(16) GPULight {
		float position_m[3];
		float radius_m;
		float color[3];
		float attenuation;
		float direction[3];
		float cos_outer;
		float cone_scale;
		float emissive_core_radius_m;
		uint32_t flags;
		uint32_t shadow_slot;
	};

	struct alignas(16) GPUInstanceMeta {
		uint32_t material_offset;
		uint32_t material_count;
		uint32_t packed_albedo_flags;
		uint32_t pad0;
	};

	struct alignas(16) GPUSplitEntry {
		float sky_vis[4];
		float sh_r[4];
		float sh_g[4];
		float sh_b[4];
	};

	struct alignas(16) GPULightVisMeta {
		int32_t box_min[3];
		uint32_t word_offset;
		int32_t box_dims[3];
		uint32_t flags;
	};

	class RenderBuffersVoxelRTGI : public RenderBufferCustomDataRD {
		GDCLASS(RenderBuffersVoxelRTGI, RenderBufferCustomDataRD)

	public:
		Size2i half_size;
		RID water_depth;
		RID water_nr;
		RID water_fb;
		RID water_refl;
		RID debug_tex;

		RID gi_raw;
		RID gi_history[2];
		RID gi_history_gbuf[2];
		uint32_t sp_tile_size = 0u;
		Size2i sp_uniform_grid;
		uint32_t sp_adaptive_rows = 0u;
		RID probe_rad[2];
		RID probe_pos;
		RID probe_norm;
		RID probe_screen_pos;
		RID tile_adaptive;
		RID gi_short_ao;
		RID adaptive_counter_buf;
		Transform3D prev_cam_xf;
		Projection prev_proj;
		Vector3 prev_sun_dir = Vector3(0.0f, 1.0f, 0.0f);
		float prev_sun_scale = -1.0f;
		float prev_sky_luma = -1.0f;
		bool has_history = false;
		uint32_t history_ping = 0u;
		uint32_t last_fg_tier = 0u;
		uint32_t last_fg_debug_mode = 0u;

		void ensure_allocated(RenderSceneBuffersRD *p_rb, bool p_need_water, bool p_need_debug, bool p_need_final_gather, uint32_t p_sp_tile_size = 8u);
		void release_textures();

		virtual void configure(RenderSceneBuffersRD *p_render_buffers) override {}
		virtual void free_data() override;
		~RenderBuffersVoxelRTGI() { release_textures(); }
	};

private:
	struct PrimitiveAllocation {
		uint32_t offset = 0;
		uint32_t count = 0;
		bool is_valid() const { return count > 0; }
	};

	struct ProxyEntry {
		RID vertex_buffer;
		RID index_buffer;
		RID blas;
		PrimitiveAllocation mat_alloc;
		uint32_t vertex_count = 0;
		uint32_t index_count = 0;
		bool dirty_blas = true;
		bool pending_gpu_upload = false;
		PackedByteArray pending_vertex_bytes;
		PackedByteArray pending_index_bytes;
	};

	struct LightVisCacheEntry {
		uint64_t light_rid_id = 0;
		uint32_t cpu_light_index = 0u;
		Vector3 position_m;
		float radius_m = 0.0f;
		int32_t box_min[3] = { 0, 0, 0 };
		int32_t box_dims[3] = { 0, 0, 0 };
		uint32_t word_offset = UINT32_MAX;
		uint32_t word_count = 0u;
		uint32_t flags = 0u;
		bool dirty = true;
		bool ever_baked = false;
	};

	struct WorldState {
		Config config;
		FrameParams frame_params;
		uint32_t debug_mode = DEBUG_NONE;
		Color fixed_debug_color = Color(0.25f, 0.85f, 0.45f, 1.0f);
		bool force_no_rt_fallback = false;

		bool gpu_allocated = false;
		bool light_vis_gpu_allocated = false;
		bool tlas_valid = false;
		bool tlas_dirty = true;
		uint32_t frame_counter = 0;
		uint32_t inject_cursor = 0;

		static constexpr uint32_t ACTIVE_STRAT_BUCKETS = 16u;

		struct ActiveDirtyBox {
			Vector3i min_cell;
			Vector3i max_cell_excl;
		};

		RID edge_mask_3d[2];
		RID sky_vis_3d[2];
		RID sh_r_3d[2];
		RID sh_g_3d[2];
		RID sh_b_3d[2];

		LocalVector<uint16_t> cpu_edge_masks[2];
		Vector<uint8_t> edge_mask_upload_bytes[2];
		Vector<uint32_t> cpu_texel_world_key[2];
		Vector<uint8_t> cpu_skyvis_queued[2];
		bool edge_mask_dirty[2] = { false, false };
		bool active_lists_full_rebuild[2] = { false, false };
		bool active_buffer_upload_dirty = false;
		LocalVector<ActiveDirtyBox> dirty_active_boxes[2];
		LocalVector<uint64_t> active_buckets[2][ACTIVE_STRAT_BUCKETS];
		LocalVector<uint32_t> cpu_active_slot[2];
		HashMap<uint64_t, uint32_t> split_active_slot[2];
		LocalVector<uint64_t> active_items_scratch;
		LocalVector<int32_t> active_lut_x[2];
		LocalVector<int32_t> active_lut_y[2];
		LocalVector<int32_t> active_lut_z[2];
		Vector3i active_lut_anchor[2];
		bool active_lut_valid[2] = { false, false };
		bool split_tables_dirty = false;
		bool light_grid_dirty = false;
		uint32_t invalidation_count = 0;

		// Dummy 1-triangle BLAS so descriptor sets always have a valid accelerationStructureEXT even on empty scenes.
		RID dummy_vb;
		RID dummy_ib;
		RID dummy_blas;
		bool dummy_blas_built = false;

		// Primitive material pool (8 bytes per primitive).
		RID primitive_buffer;
		uint32_t primitive_capacity = 0;
		uint32_t primitive_bump = 0;
		bool primitive_full_upload_dirty = false;
		uint32_t primitive_dirty_min = UINT32_MAX;
		uint32_t primitive_dirty_max_excl = 0;
		LocalVector<PrimitiveAllocation> primitive_free_list;
		LocalVector<PackedPrimitive> cpu_primitives;

		// Emissive palette (up to 64 vec4 colors).
		RID emissive_palette_buffer;
		LocalVector<float> emissive_palette_data;

		// Geometry proxies.
		HashMap<uint64_t, ProxyEntry> chunks;
		HashMap<uint64_t, ProxyEntry> shared_assets;
		HashMap<uint64_t, DynamicInstanceRecord> dynamic_instances;

		// TLAS & instance metadata.
		RID tlas;
		uint32_t tlas_capacity = 0;
		RID instance_meta_buffer;
		uint32_t instance_meta_capacity = 0;
		LocalVector<RD::AccelerationStructureInstance> tlas_instances_scratch;
		LocalVector<GPUInstanceMeta> instance_meta_scratch;

		// Split cell lookup & pool.
		RID split_lookup_buffer;
		uint32_t split_lookup_mask = 0;
		RID split_pool_buffer;
		HashMap<uint32_t, uint32_t> split_key_to_slot;
		LocalVector<uint32_t> split_free_slots;
		uint32_t split_next_slot = 0;

		// Active & SkyVis work lists.
		RID active_cell_buffer;
		uint32_t active_cell_capacity = 0;
		uint32_t active_cell_count = 0;
		RID skyvis_work_buffer;
		uint32_t skyvis_work_capacity = 0;
		uint32_t skyvis_pending_count = 0;
		LocalVector<uint64_t> skyvis_pending_items[2];
		LocalVector<uint32_t> clear_cells_pending;
		RID clear_work_buffer;
		uint32_t clear_work_capacity = 0;

		// Staging buffer & atomic counter.
		RID staging_buffer;
		RID staging_counter_buffer;

		// Local lights & 8x8x8m light grid.
		LocalVector<LightRecord> cpu_lights;
		HashMap<uint64_t, uint32_t> light_rid_to_index;
		RID local_lights_buffer;
		uint32_t local_lights_capacity = 0;
		RID light_grid_buffer;
		uint32_t light_grid_capacity = 0;
		Vector3 light_grid_origin_m;
		Vector3i light_grid_dims = Vector3i(32, 8, 32);
		float light_grid_cell_size_m = 8.0f;
		RID view_light_map_buffer;
		uint32_t view_light_map_capacity = 0;
		bool local_lights_upload_dirty = false;

		// Conservative voxel local light visibility (RT-free).
		RID light_occ_3d;
		LocalVector<uint16_t> cpu_light_occ_masks;
		bool light_occ_dirty = false;
		bool has_explicit_light_occ = false;
		RID light_vis_meta_buffer;
		uint32_t light_vis_meta_capacity = 0;
		RID light_vis_bits_buffer;
		uint32_t light_vis_bits_capacity = 0;
		LocalVector<LightVisCacheEntry> light_vis_cache;
		HashMap<uint64_t, uint32_t> light_rid_to_vis_meta;
		bool light_vis_layout_dirty = true;

		// Per-frame UBO.
		RID frame_params_ubo;

		// Lighting regime tracking for rapid SH convergence across dawn/dusk/time-jumps.
		bool has_prev_world_lighting = false;
		Vector3 prev_world_sun_dir = Vector3(0.0f, 1.0f, 0.0f);
		Color prev_world_sun_color = Color(1.0f, 1.0f, 1.0f, 1.0f);
		float prev_world_sun_scale = 0.0f;
		float prev_world_sky_luma = 0.0f;
		uint32_t prev_light_count = 0u;
		float prev_light_energy_sum = 0.0f;
		uint32_t sh_fast_converge_remaining = 0u;

		// Exposed external texture wrappers / last known water reflection RD RID.
		RID last_water_refl_rd;
		RID last_debug_tex_rd;
	};

	mutable RID_Owner<WorldState, true> world_owner;
	HashMap<RID, RID> viewport_to_world;
	mutable Mutex viewport_rd_mutex;
	HashMap<RID, RID> viewport_to_water_refl_rd;
	HashMap<RID, RID> viewport_to_debug_rd;

	std::atomic<bool> rt_supported{ false };
	bool shaders_initialized = false;
	bool light_vis_shader_initialized = false;
	bool shared_defaults_initialized = false;

	enum SkyvisVariant {
		SKYVIS_VARIANT_TRACE = 0,
		SKYVIS_VARIANT_CLEAR = 1,
		SKYVIS_VARIANT_CLEAR_SPLIT_SH = 2,
		SKYVIS_VARIANT_MAX = 3,
	};
	VoxelRtGiSkyvisShaderRD skyvis_shader;
	RID skyvis_version;
	PipelineDeferredRD skyvis_pipelines[SKYVIS_VARIANT_MAX];

	enum InjectVariant {
		INJECT_VARIANT_INJECT = 0,
		INJECT_VARIANT_COMMIT = 1,
		INJECT_VARIANT_MAX = 2,
	};
	VoxelRtGiInjectShaderRD inject_shader;
	RID inject_version;
	PipelineDeferredRD inject_pipelines[INJECT_VARIANT_MAX];

	enum ResolveVariant {
		RESOLVE_VARIANT_AMBIENT = 0,
		RESOLVE_VARIANT_DEBUG_HIT = 1,
		RESOLVE_VARIANT_TEMPORAL = 2,
		RESOLVE_VARIANT_ATROUS = 3,
		RESOLVE_VARIANT_MAX = 4,
	};
	VoxelRtGiResolveShaderRD resolve_shader;
	RID resolve_version;
	PipelineDeferredRD resolve_pipelines[RESOLVE_VARIANT_MAX];

	VoxelRtGiLightVisShaderRD light_vis_shader;
	RID light_vis_version;
	PipelineDeferredRD light_vis_pipeline;

	enum ScreenProbeVariant {
		SP_VARIANT_PLACE_UNIFORM = 0,
		SP_VARIANT_PLACE_ADAPTIVE = 1,
		SP_VARIANT_TRACE = 2,
		SP_VARIANT_FILTER = 3,
		SP_VARIANT_CONVERT_IRR = 4,
		SP_VARIANT_SHORT_RANGE_AO = 5,
		SP_VARIANT_INTEGRATE = 6,
		SP_VARIANT_MAX = 7,
	};
	VoxelRtGiScreenProbeShaderRD screen_probe_shader;
	RID screen_probe_version;
	PipelineDeferredRD screen_probe_pipelines[SP_VARIANT_MAX];

	VoxelRtGiWaterReflShaderRD water_refl_shader;
	RID water_refl_version;
	PipelineDeferredRD water_refl_pipeline;

	RID default_storage_buffer;
	RID default_mask_3d;
	RID nearest_clamp_sampler;
	RID linear_clamp_sampler;

	void _ensure_shared_defaults();
	void _ensure_light_vis_shader();
	void _ensure_shaders();
	void _release_world_rt_gi_resources(WorldState *p_world);
	void _release_world_light_vis_resources(WorldState *p_world);
	void _release_world_gpu_resources(WorldState *p_world);
	void _free_proxy_entry(WorldState *p_world, ProxyEntry &p_entry);
	bool _materialize_proxy_entry(ProxyEntry &p_entry);
	PrimitiveAllocation _alloc_primitives(WorldState *p_world, uint32_t p_count, const PackedPrimitive *p_data);
	void _free_primitives(WorldState *p_world, PrimitiveAllocation p_alloc);
	void _sync_primitives_buffer(WorldState *p_world);
	void _ensure_world_light_vis_resources(WorldState *p_world);
	void _ensure_world_gpu_resources(WorldState *p_world);
	void _rebuild_acceleration_structures(WorldState *p_world);
	void _upload_local_lights_buffer(WorldState *p_world);
	void _rebuild_light_grid(WorldState *p_world);
	void _rebuild_active_and_skyvis_lists(WorldState *p_world);
	void _dispatch_skyvis_and_inject(WorldState *p_world, uint32_t p_inject_dispatch);
	void _update_and_dispatch_local_light_vis(WorldState *p_world, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count);
	void _store_transform_mat4(const Transform3D &p_xform, float *r_out);
	void _store_projection_mat4(const Projection &p_proj, float *r_out);

public:
	static VoxelRTGI *singleton;
	static VoxelRTGI *get_singleton() { return singleton; }

	void init();
	void free();
	bool is_supported() const { return rt_supported.load(std::memory_order_acquire); }

	RID world_create();
	void world_free(RID p_world);
	bool owns_world(RID p_rid) const { return world_owner.owns(p_rid); }

	void viewport_bind_world(RID p_viewport, RID p_world);
	RID viewport_get_world(RID p_viewport) const;

	void world_set_config(RID p_world, const Config &p_config);
	void world_set_frame_params(RID p_world, const FrameParams &p_params);
	void world_set_debug_mode(RID p_world, uint32_t p_mode, const Color &p_fixed_color);
	void world_set_force_no_rt_fallback(RID p_world, bool p_force);

	void world_upsert_chunk_proxy(RID p_world, uint64_t p_chunk_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes);
	void world_remove_chunk_proxy(RID p_world, uint64_t p_chunk_key);
	void world_register_shared_asset(RID p_world, uint64_t p_asset_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes);
	void world_unregister_shared_asset(RID p_world, uint64_t p_asset_key);
	void world_update_dynamic_instances(RID p_world, const PackedByteArray &p_instance_bytes, bool p_replace_all);

	void world_upload_voxel_masks(RID p_world, uint32_t p_level, const Vector3i &p_box_min, const Vector3i &p_box_size, const PackedByteArray &p_masks_u16_bytes, const PackedByteArray &p_split_keys_bytes, bool p_clear_box_only);
	void world_push_invalidation_boxes(RID p_world, uint32_t p_level, const PackedByteArray &p_boxes_i32_bytes, bool p_mark_skyvis_dirty);
	void world_update_local_lights(RID p_world, const PackedByteArray &p_lights_bytes);
	void world_set_emissive_palette(RID p_world, const PackedByteArray &p_rgba_f32_bytes);

	bool is_active_for_viewport(RID p_viewport) const;
	bool is_local_light_vis_active_for_viewport(RID p_viewport) const;
	uint32_t get_water_prepass_layer_mask_for_viewport(RID p_viewport) const;

	RID viewport_get_light_occ_texture(RID p_viewport) const;
	RID viewport_get_view_light_map_buffer(RID p_viewport) const;
	RID viewport_get_light_vis_meta_buffer(RID p_viewport) const;
	RID viewport_get_light_vis_bits_buffer(RID p_viewport) const;
	RID get_default_mask_3d() const { return default_mask_3d; }
	RID viewport_get_water_prepass_fb(const Ref<RenderSceneBuffersRD> &p_rb);
	RID viewport_get_water_reflection_rd_rid(RID p_viewport) const;
	RID viewport_get_debug_rd_rid(RID p_viewport) const;
	void viewport_release_render_buffers(RID p_viewport, const Ref<RenderSceneBuffersRD> &p_rb);

	void process_pre_opaque(const RenderDataRD *p_render_data, const Ref<RenderSceneBuffersRD> &p_rb, RID p_normal_roughness, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count, uint32_t p_cluster_shift, uint32_t p_cluster_width, uint32_t p_cluster_type_size, uint32_t p_max_cluster_div32);
	void process_local_light_vis_only(const RenderDataRD *p_render_data, LightStorage *p_light_storage, uint32_t p_omni_count, uint32_t p_spot_count);
	void process_water_reflection(const RenderDataRD *p_render_data, const Ref<RenderSceneBuffersRD> &p_rb);

	VoxelRTGI();
	~VoxelRTGI();
};

} // namespace RendererRD
