extends SceneTree
## GPU velocity and camera-cut regression for a real desktop viewport.
## DEFERRED_TEMPORAL_REPORT names the output file; DEFERRED_TEMPORAL_MODE is "taa", "fsr2" or "dlss".

const SIZE := Vector2i(192, 128)
const ORTHO_HEIGHT := 4.0

class MotionProbe extends CompositorEffect:
	var armed := false
	var buffers: RenderSceneBuffersRD
	var pre_color := PackedFloat32Array()
	var completed := PackedFloat32Array()
	var history_id := 0
	var coverage := -1
	var shader := RID()
	var pipeline := RID()
	var sampler := RID()
	var result := RID()
	var failure := ""

	func _init() -> void:
		effect_callback_type = EFFECT_CALLBACK_TYPE_POST_OPAQUE

	func _render_callback(_stage: int, data: RenderData) -> void:
		if not armed:
			return
		armed = false
		buffers = data.get_render_scene_buffers() as RenderSceneBuffersRD
		pre_color = read_square(buffers.get_color_layer(0))
		coverage = -1
		if buffers.has_texture(&"deferred_opaque", &"instance"):
			var size := buffers.get_internal_size()
			var raw := RenderingServer.get_rendering_device().texture_get_data(buffers.get_texture(&"deferred_opaque", &"instance"), 0)
			if raw.size() == size.x * size.y * 8:
				coverage = raw.decode_u32((size.x * (size.y >> 1) + (size.x >> 1)) * 8 + 4) & 255

	func read_final() -> void:
		var color := buffers.get_color_layer(0)
		history_id = 0
		if buffers.has_texture(&"taa", &"history"):
			color = buffers.get_texture(&"taa", &"history")
			history_id = color.get_id()
		elif buffers.has_texture(&"render_buffers", &"color_upscaled"):
			color = buffers.get_texture_slice(&"render_buffers", &"color_upscaled", 0, 0, 1, 1)
		completed = read_square(color)

	func read_square(color: RID) -> PackedFloat32Array:
		var rd := RenderingServer.get_rendering_device()
		if not shader.is_valid():
			var src := RDShaderSource.new()
			src.source_compute = """#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set=0, binding=0) uniform sampler2D velocity;
layout(set=0, binding=1) uniform sampler2D color;
layout(set=0, binding=2) uniform sampler2D depth;
layout(set=0, binding=3, std430) writeonly buffer Samples { vec4 samples[]; };
void main() {
    ivec2 size = textureSize(velocity, 0);
    ivec2 p = size / 2 + ivec2(gl_LocalInvocationID.xy) - 4;
    ivec2 cp = ivec2((vec2(p) + 0.5) * vec2(textureSize(color, 0)) / vec2(size));
    samples[gl_LocalInvocationIndex] = vec4(texelFetch(velocity, p, 0).xy * vec2(size), texelFetch(color, cp, 0).r, texelFetch(depth, p, 0).r);
}
"""
			var spirv := rd.shader_compile_spirv_from_source(src)
			if not spirv.compile_error_compute.is_empty():
				failure = spirv.compile_error_compute
				return PackedFloat32Array()
			shader = rd.shader_create_from_spirv(spirv)
			pipeline = rd.compute_pipeline_create(shader)
			sampler = rd.sampler_create(RDSamplerState.new())
			result = rd.storage_buffer_create(64 * 16)
		var uniforms: Array[RDUniform] = []
		for tex in [buffers.get_velocity_layer(0), color, buffers.get_depth_layer(0)]:
			var image := RDUniform.new()
			image.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
			image.binding = uniforms.size()
			image.add_id(sampler)
			image.add_id(tex)
			uniforms.append(image)
		var output := RDUniform.new()
		output.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
		output.binding = 3
		output.add_id(result)
		uniforms.append(output)
		var bindings := rd.uniform_set_create(uniforms, shader, 0)
		if not bindings.is_valid():
			failure = "Motion readback bindings unavailable"
			return PackedFloat32Array()
		var list := rd.compute_list_begin()
		rd.compute_list_bind_compute_pipeline(list, pipeline)
		rd.compute_list_bind_uniform_set(list, bindings, 0)
		rd.compute_list_dispatch(list, 1, 1, 1)
		rd.compute_list_end()
		var samples := rd.buffer_get_data(result).to_float32_array()
		rd.free_rid(bindings)
		return samples

	func release() -> void:
		var rd := RenderingServer.get_rendering_device()
		for resource in [result, sampler, pipeline, shader]:
			if resource.is_valid():
				rd.free_rid(resource)

var viewport := SubViewport.new()
var probe := MotionProbe.new()
var rows: Array[Dictionary] = []
var ok := true
var mode: String
var requested: int

func _initialize() -> void:
	run.call_deferred()

func read_frame() -> void:
	probe.armed = true
	await RenderingServer.frame_post_draw
	RenderingServer.call_on_render_thread(probe.read_final)
	RenderingServer.force_sync()

func measure(phase: String, expected: Vector2, radial_scale: float = 0.0) -> void:
	if probe.completed.size() != 256:
		ok = false
		return
	var errors: Array[float] = []
	for i in 64:
		var actual := Vector2(probe.completed[4 * i], probe.completed[4 * i + 1])
		var center_offset := Vector2(float(i % 8) - 3.5, float(i >> 3) - 3.5)
		errors.append(actual.distance_to(expected + center_offset * radial_scale))
	errors.sort()
	var p95 := errors[60]
	rows.append({"case": phase, "expected_center_px": [expected.x, expected.y], "radial_scale": radial_scale, "actual_top_left_px": [probe.completed[0], probe.completed[1]], "error_p95_px": p95, "center_model": probe.coverage})
	ok = ok and is_finite(p95) and p95 <= 0.5

func make_camera() -> Camera3D:
	var camera := Camera3D.new()
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = ORTHO_HEIGHT
	camera.position.z = 3.0
	viewport.add_child(camera)
	camera.current = true
	return camera

func run() -> void:
	mode = OS.get_environment("DEFERRED_TEMPORAL_MODE")
	requested = int(ProjectSettings.get_setting("rendering/renderer/forward_plus/opaque_shading", 0))
	viewport.size = SIZE
	viewport.own_world_3d = true
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	if mode == "dlss" or mode == "fsr2":
		# Native SDKs have minimum dimensions per preset.
		viewport.size = Vector2i(1440, 810)
		viewport.scaling_3d_mode = Viewport.SCALING_3D_MODE_DLSS if mode == "dlss" else Viewport.SCALING_3D_MODE_FSR2
		viewport.scaling_3d_scale = 2.0 / 3.0
	else:
		mode = "taa"
		viewport.use_taa = true
	root.add_child(viewport)
	var world := WorldEnvironment.new()
	world.environment = Environment.new()
	world.environment.background_mode = Environment.BG_COLOR
	world.environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	world.environment.reflected_light_source = Environment.REFLECTION_SOURCE_DISABLED
	world.compositor = Compositor.new()
	world.compositor.compositor_effects = [probe]
	viewport.add_child(world)
	var camera := make_camera()
	var mesh := MeshInstance3D.new()
	var quad := QuadMesh.new()
	quad.size = Vector2(2.0, 2.0)
	mesh.mesh = quad
	var mat := StandardMaterial3D.new()
	mat.emission_enabled = true
	mat.emission = Color(0.1, 0.2, 0.3)
	mesh.material_override = mat
	viewport.add_child(mesh)
	var floor_mesh := MeshInstance3D.new()
	var base := QuadMesh.new()
	base.size = Vector2(6, 4)
	floor_mesh.position.z = -0.3
	floor_mesh.mesh = base
	floor_mesh.material_override = mat
	viewport.add_child(floor_mesh)
	for i in 90:
		await process_frame
	await read_frame()
	var input := probe.buffers.get_internal_size()
	var px_per_unit := input.y / ORTHO_HEIGHT
	measure("static_jitter", Vector2.ZERO)
	ok = ok and (requested == 0 or probe.coverage == 1)
	await process_frame
	mesh.position.x += 3.0 / px_per_unit
	await read_frame()
	measure("rigid_x", Vector2(-3, 0))
	# CZ can keep an instance's previous transform across several render frames.
	# Isolate camera-only motion after the rigid-object sample has settled.
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	await process_frame
	camera.position.y += 2.0 / px_per_unit
	await read_frame()
	measure("camera_y", Vector2(0, -2))
	var wind := ShaderMaterial.new()
	wind.shader = Shader.new()
	# The material encodes the exact displacement in red, so the independent
	# expected velocity does not rely on frame scheduling or a wall-clock estimate.
	wind.shader.code = """shader_type spatial;
render_mode unshaded;
void vertex() { VERTEX.x += 0.25 * sin(TIME * 8.0); }
void fragment() { ALBEDO = vec3(0.5 + 0.25 * sin(TIME * 8.0), 0.15, 0.1); }
"""
	mesh.material_override = wind
	for i in 40:
		await process_frame
	await read_frame()
	for step in 12:
		var last_r := probe.pre_color[2]
		await process_frame
		await read_frame()
		measure("wind_%02d" % step, Vector2((last_r - probe.pre_color[2]) * px_per_unit, 0))
	var old_history := probe.history_id
	await process_frame
	print("Temporal fixture camera cut")
	var second_camera := make_camera()
	second_camera.position = camera.position
	mesh.material_override = mat
	mat.emission = Color(0.8, 0.1, 0.1)
	await read_frame()
	var cut_delta := absf(probe.pre_color[2] - probe.completed[2])
	if mode == "taa" and requested == 1:
		ok = ok and old_history != 0 and probe.history_id != old_history and cut_delta <= 0.002
	elif mode != "taa" and requested == 1:
		# Only meaningful after verifying actual FSR2/DLSS dispatch in the GPU trace.
		ok = ok and cut_delta <= 0.02
	var cut_history_changed: Variant = probe.history_id != old_history if mode == "taa" else null
	var report := {"ok": ok and probe.failure.is_empty(), "mode": mode, "requested": requested,
		"driver": RenderingServer.get_current_rendering_driver_name(), "internal": [input.x, input.y],
		"output": [viewport.size.x, viewport.size.y], "samples_per_roi": 64, "threshold_px": 0.5,
		"cut_history_changed": cut_history_changed, "cut_hdr_difference": cut_delta,
		"failure": probe.failure, "measurements": rows}
	var path := OS.get_environment("DEFERRED_TEMPORAL_REPORT")
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		push_error("Set DEFERRED_TEMPORAL_REPORT to a writable JSON path")
		quit(2)
		return
	file.store_string(JSON.stringify(report, "  "))
	file.close()
	RenderingServer.call_on_render_thread(probe.release)
	RenderingServer.force_sync()
	quit(0 if report.ok else 1)
