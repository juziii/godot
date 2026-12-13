/**************************************************************************/
/*  renderer_compositor.h                                                 */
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

#include "servers/display/display_server_enums.h"
#include "servers/rendering/rendering_server_enums.h"
#include "servers/rendering/rendering_server_types.h"

class RendererCanvasRender;
class RendererSceneRender;

class RendererFog;
class RendererGI;
class RendererLightStorage;
class RendererMaterialStorage;
class RendererMeshStorage;
class RendererParticlesStorage;
class RendererTextureStorage;
class RendererUtilities;

class Image;
struct Color;

class RendererCompositor {
private:
	bool xr_enabled = false;
	static RendererCompositor *singleton;

protected:
	static RendererCompositor *(*_create_func)();
	bool back_end = false;
	static bool low_end;

public:
	static RendererCompositor *create();

	virtual RendererCanvasRender *get_canvas() = 0;
	virtual RendererSceneRender *get_scene() = 0;

	virtual RendererFog *get_fog() = 0;
	virtual RendererGI *get_gi() = 0;
	virtual RendererLightStorage *get_light_storage() = 0;
	virtual RendererMaterialStorage *get_material_storage() = 0;
	virtual RendererMeshStorage *get_mesh_storage() = 0;
	virtual RendererParticlesStorage *get_particles_storage() = 0;
	virtual RendererTextureStorage *get_texture_storage() = 0;
	virtual RendererUtilities *get_utilities() = 0;

	virtual void set_boot_image_with_stretch(const Ref<Image> &p_image, const Color &p_color, RSE::SplashStretchMode p_stretch_mode, bool p_use_filter = true) = 0;

	virtual void initialize() = 0;
	virtual void begin_frame(double frame_step) = 0;
	virtual void prepare_frame() {}

	virtual RID gpu_scene_allocate() { return RID(); }
	virtual void gpu_scene_initialize(RID p_scene) {}
	virtual bool gpu_scene_free(RID p_rid) { return false; }
	virtual void gpu_scene_set_scenario(RID p_scene, RID p_scenario) {}
	virtual void gpu_scene_set_enabled(RID p_scene, bool p_enabled) {}
	virtual void gpu_scene_set_lod_bias(RID p_scene, float p_main_error_px, float p_shadow_error_px) {}
	virtual void gpu_scene_set_min_screen_radius(RID p_scene, float p_main_min_px, float p_shadow_min_px) {}
	virtual void gpu_scene_bind_mesh_surface(RID p_scene, int p_surface_group_id, RID p_mesh, int p_surface) {}
	virtual void gpu_scene_create_bucket(RID p_scene, int p_bucket_id, RID p_material, bool p_mirrored, uint32_t p_layers, int p_cast_shadow, bool p_non_uniform_scale) {}
	virtual void gpu_scene_destroy_bucket(RID p_scene, int p_bucket_id) {}
	virtual void gpu_scene_set_bucket_material(RID p_scene, int p_bucket_id, RID p_material) {}
	virtual void gpu_scene_set_bucket_shader_parameter(RID p_scene, int p_bucket_id, const StringName &p_param, const Variant &p_value) {}
	virtual void gpu_scene_update_instances_packed(RID p_scene, const PackedByteArray &p_packed_patches) {}
	virtual void gpu_scene_free_instances(RID p_scene, const PackedInt32Array &p_handles) {}

	/* VOXEL RT GI API */

	virtual bool voxel_rt_gi_is_supported() const { return false; }
	virtual RID voxel_rt_gi_world_create() { return RID(); }
	virtual void voxel_rt_gi_viewport_bind_world(RID p_viewport, RID p_world) {}
	virtual void voxel_rt_gi_world_set_config_packed(RID p_world, const PackedByteArray &p_config_bytes) {}
	virtual void voxel_rt_gi_world_set_frame_params_packed(RID p_world, const PackedByteArray &p_params_bytes) {}
	virtual void voxel_rt_gi_world_set_debug_mode(RID p_world, int p_mode, const Color &p_fixed_color) {}
	virtual void voxel_rt_gi_world_set_force_no_rt_fallback(RID p_world, bool p_force) {}
	virtual void voxel_rt_gi_world_upsert_chunk_proxy(RID p_world, int64_t p_chunk_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes) {}
	virtual void voxel_rt_gi_world_remove_chunk_proxy(RID p_world, int64_t p_chunk_key) {}
	virtual void voxel_rt_gi_world_register_shared_asset(RID p_world, int64_t p_asset_key, const PackedByteArray &p_vertices_bytes, const PackedByteArray &p_indices_bytes, const PackedByteArray &p_primitives_bytes) {}
	virtual void voxel_rt_gi_world_unregister_shared_asset(RID p_world, int64_t p_asset_key) {}
	virtual void voxel_rt_gi_world_update_dynamic_instances(RID p_world, const PackedByteArray &p_instance_bytes, bool p_replace_all) {}
	virtual void voxel_rt_gi_world_upload_voxel_masks(RID p_world, int p_level, const Vector3i &p_box_min, const Vector3i &p_box_size, const PackedByteArray &p_masks_u16_bytes, const PackedByteArray &p_split_keys_bytes, bool p_clear_box_only) {}
	virtual void voxel_rt_gi_world_push_invalidation_boxes(RID p_world, int p_level, const PackedByteArray &p_boxes_i32_bytes, bool p_mark_skyvis_dirty) {}
	virtual void voxel_rt_gi_world_update_local_lights(RID p_world, const PackedByteArray &p_lights_bytes) {}
	virtual void voxel_rt_gi_world_set_emissive_palette(RID p_world, const PackedByteArray &p_rgba_f32_bytes) {}
	virtual RID voxel_rt_gi_viewport_get_water_reflection_rd_rid(RID p_viewport) const { return RID(); }
	virtual RID voxel_rt_gi_viewport_get_debug_rd_rid(RID p_viewport) const { return RID(); }

	virtual void blit_render_targets_to_screen(DisplayServerEnums::WindowID p_screen, const RenderingServerTypes::BlitToScreen *p_render_targets, int p_amount) = 0;

	virtual bool is_opengl() = 0;
	virtual void gl_end_frame(bool p_swap_buffers) = 0;
	virtual void end_frame(bool p_present) = 0;
	virtual void finalize() = 0;
	virtual uint64_t get_frame_number() const = 0;
	virtual double get_frame_delta_time() const = 0;
	virtual double get_total_time() const = 0;
	virtual bool can_create_resources_async() const = 0;

	static bool is_low_end() { return low_end; }
	virtual bool is_xr_enabled() const;

	static RendererCompositor *get_singleton() { return singleton; }
	RendererCompositor();
	virtual ~RendererCompositor();
};
