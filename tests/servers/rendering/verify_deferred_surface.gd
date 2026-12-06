extends SceneTree
## Run with the desktop Vulkan renderer in a project requesting Forward or Deferred.
## Set DEFERRED_SURFACE_REPORT to the output JSON path. Readbacks are outside performance runs.

const VALUES := [0.0, 0.0015, 0.018, 0.49995, 0.5, 0.50005, 1.0]

class SurfaceProbe extends CompositorEffect:
	var armed := false
	var result := {}
	var shader := RID()
	var pipeline := RID()
	var sampler := RID()
	var buffer := RID()

	func _init() -> void:
		effect_callback_type = EFFECT_CALLBACK_TYPE_POST_OPAQUE

	func _render_callback(_stage: int, data: RenderData) -> void:
		if not armed:
			return
		armed = false
		var buffers := data.get_render_scene_buffers() as RenderSceneBuffersRD
		var rd := RenderingServer.get_rendering_device()
		var size := buffers.get_internal_size()
		var pixel := (size.y / 2) * size.x + size.x / 2
		if not shader.is_valid():
			var source := RDShaderSource.new()
			source.source_compute = """#version 450
layout(local_size_x = 1) in;
layout(set=0, binding=0) uniform sampler2D hdr;
layout(set=0, binding=1, std430) writeonly buffer Result { vec4 center; };
void main() { center = texelFetch(hdr, textureSize(hdr, 0) / 2, 0); }
"""
			shader = rd.shader_create_from_spirv(rd.shader_compile_spirv_from_source(source))
			pipeline = rd.compute_pipeline_create(shader)
			sampler = rd.sampler_create(RDSamplerState.new())
			buffer = rd.storage_buffer_create(16)
		var hdr := RDUniform.new()
		hdr.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
		hdr.binding = 0
		hdr.add_id(sampler)
		hdr.add_id(buffers.get_color_layer(0))
		var output := RDUniform.new()
		output.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
		output.binding = 1
		output.add_id(buffer)
		var bindings := rd.uniform_set_create([hdr, output], shader, 0)
		var list := rd.compute_list_begin()
		rd.compute_list_bind_compute_pipeline(list, pipeline)
		rd.compute_list_bind_uniform_set(list, bindings, 0)
		rd.compute_list_dispatch(list, 1, 1, 1)
		rd.compute_list_end()
		var rgb := rd.buffer_get_data(buffer).to_float32_array()
		rd.free_rid(bindings)
		result = {"hdr": Array(rgb), "finite": is_finite(rgb[0]) and is_finite(rgb[1]) and is_finite(rgb[2])}
		if buffers.has_texture(&"deferred_opaque", &"surface"):
			var surface := rd.texture_get_data(buffers.get_texture(&"deferred_opaque", &"surface"), 0)
			var emission := rd.texture_get_data(buffers.get_texture(&"deferred_opaque", &"emission"), 0)
			var instance := rd.texture_get_data(buffers.get_texture(&"deferred_opaque", &"instance"), 0)
			var roughness_bits := PackedByteArray()
			roughness_bits.resize(4)
			roughness_bits.encode_u16(0, surface.decode_u16(pixel * 8))
			roughness_bits.encode_u16(2, emission.decode_u16(pixel * 8 + 6) - 0x0400)
			result["roughness"] = roughness_bits.decode_float(0)
			result["emissive"] = emission.decode_half(pixel * 8)
			result["mask"] = instance.decode_u32(pixel * 8)
			result["model"] = instance.decode_u32(pixel * 8 + 4) & 255

	func release() -> void:
		var rd := RenderingServer.get_rendering_device()
		for resource in [buffer, sampler, pipeline, shader]:
			if resource.is_valid():
				rd.free_rid(resource)

func _initialize() -> void:
	run.call_deferred()

func run() -> void:
	var rd := RenderingServer.get_rendering_device()
	if rd == null:
		push_error("A real RenderingDevice is required")
		quit(2)
		return
	var viewport := SubViewport.new()
	viewport.size = Vector2i(128, 96)
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	viewport.own_world_3d = true
	root.add_child(viewport)
	var world := WorldEnvironment.new()
	world.environment = Environment.new()
	world.environment.background_mode = Environment.BG_COLOR
	world.environment.background_color = Color.BLACK
	world.environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	world.environment.ambient_light_color = Color.WHITE
	world.environment.ambient_light_energy = 0.1
	world.environment.reflected_light_source = Environment.REFLECTION_SOURCE_DISABLED
	var probe := SurfaceProbe.new()
	world.compositor = Compositor.new()
	world.compositor.compositor_effects = [probe]
	viewport.add_child(world)
	var camera := Camera3D.new()
	camera.position.z = 3.0
	viewport.add_child(camera)
	var mesh := MeshInstance3D.new()
	mesh.mesh = QuadMesh.new()
	mesh.mesh.size = Vector2(3.0, 3.0)
	mesh.layers = 1 << 19
	viewport.add_child(mesh)
	var material := StandardMaterial3D.new()
	material.albedo_color = Color(0.6, 0.3, 0.15)
	mesh.material_override = material
	var lamp := OmniLight3D.new()
	lamp.position = Vector3(0.5, 0.2, 2.0)
	lamp.omni_range = 10.0
	lamp.light_cull_mask = mesh.layers
	viewport.add_child(lamp)
	var requested := int(ProjectSettings.get_setting("rendering/renderer/forward_plus/opaque_shading", 0))
	var rows := []
	var ok := true
	for value in VALUES + [0.4]:
		var high_emission: bool = value == 0.4
		material.roughness = value
		if high_emission:
			lamp.visible = false
			material.emission_enabled = true
			material.emission = Color.WHITE
			material.emission_energy_multiplier = 100000.0
			camera.attributes = CameraAttributesPractical.new()
			camera.attributes.exposure_multiplier = 0.1
		for i in 5:
			await process_frame
			RenderingServer.force_draw(false)
		# Specialized PSOs compile asynchronously. Wait for this material's data,
		# including the first frame after its emission variant is installed.
		var row := {}
		var deadline := Time.get_ticks_msec() + 8000
		while Time.get_ticks_msec() < deadline:
			probe.result = {}
			probe.armed = true
			RenderingServer.force_draw(false)
			RenderingServer.force_sync()
			row = probe.result.duplicate()
			if requested == 0 or (row.get("model", 0) == 1 and row.get("mask", 0) == mesh.layers and absf(row.get("roughness", -1.0) - value) <= maxf(0.0000001, value * 0.001) and (not high_emission or row.get("emissive", 0) > 9000.0)):
				break
			await process_frame
		row["input"] = value
		row["high_emission"] = high_emission
		ok = ok and bool(row.get("finite", false))
		if requested == 1:
			ok = ok and row.get("model", 0) == 1 and row.get("mask", 0) == mesh.layers
			ok = ok and absf(row.get("roughness", -1.0) - value) <= maxf(0.0000001, value * 0.001)
		if high_emission:
			ok = ok and absf(row.get("hdr", [0])[0] - 10000.0) < 16.0
			if requested == 1:
				ok = ok and absf(row.get("emissive", 0) - 10000.0) < 16.0
		rows.append(row)
	# Resize forces every private attachment and framebuffer to be recreated.
	viewport.size = Vector2i(98, 74)
	camera.attributes = null
	material.emission_enabled = false
	material.roughness = 0.5
	lamp.visible = true
	var layer_cases := {}
	for state in ["matched", "excluded", "unlit", "background"]:
		lamp.light_cull_mask = mesh.layers if state == "matched" else 1
		lamp.visible = state != "unlit"
		mesh.visible = state != "background"
		for i in 8:
			await process_frame
			RenderingServer.force_draw(false)
		probe.armed = true
		RenderingServer.force_draw(false)
		RenderingServer.force_sync()
		layer_cases[state] = probe.result.duplicate()
	var matched: float = layer_cases.matched.hdr[0]
	var excluded: float = layer_cases.excluded.hdr[0]
	var unlit: float = layer_cases.unlit.hdr[0]
	ok = ok and matched > excluded + 0.02 and absf(excluded - unlit) < 0.0005
	ok = ok and layer_cases.background.hdr[0] == 0.0
	if requested == 1:
		ok = ok and layer_cases.excluded.get("mask", 0) == mesh.layers and layer_cases.background.get("model", -1) == 0
	var report := {"requested": requested, "gpu": rd.get_device_name(), "rows": rows, "layers_after_resize": layer_cases, "ok": ok}
	var path := OS.get_environment("DEFERRED_SURFACE_REPORT")
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		push_error("Cannot write DEFERRED_SURFACE_REPORT")
		quit(2)
		return
	file.store_string(JSON.stringify(report, "  "))
	file.close()
	RenderingServer.call_on_render_thread(probe.release)
	RenderingServer.force_sync()
	print("Deferred surface readback: ", ok)
	quit(0 if ok else 1)
