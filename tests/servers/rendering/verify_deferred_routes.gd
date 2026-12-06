extends SceneTree
## Software or hardware Vulkan, Forward+. Launch a fresh process per project setting.
## DEFERRED_ROUTE_CASE = "standard", "effects", or "msaa".
## --verbose exposes the selected route. This fixture does not benchmark GPU time.

class Probe extends CompositorEffect:
	var covered := false
	var checked := false

	func _init() -> void:
		effect_callback_type = EFFECT_CALLBACK_TYPE_POST_OPAQUE

	func _render_callback(_stage: int, data: RenderData) -> void:
		var buffers := data.get_render_scene_buffers() as RenderSceneBuffersRD
		checked = true
		if buffers.has_texture(&"deferred_opaque", &"instance"):
			var rd := RenderingServer.get_rendering_device()
			var raw := rd.texture_get_data(buffers.get_texture(&"deferred_opaque", &"instance"), 0)
			for offset in range(4, raw.size(), 8):
				if (raw.decode_u32(offset) & 255) != 0:
					covered = true
					break

func _initialize() -> void:
	run.call_deferred()

func add_mesh(viewport: SubViewport, mesh: Mesh, pos: Vector3, color: Color) -> MeshInstance3D:
	var result := MeshInstance3D.new()
	var material := StandardMaterial3D.new()
	material.albedo_color = color
	material.roughness = 0.24
	material.metallic = 0.3
	if color.a < 1.0:
		material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	result.mesh = mesh
	result.material_override = material
	viewport.add_child(result)
	result.position = pos
	return result

func run() -> void:
	var route_case := OS.get_environment("DEFERRED_ROUTE_CASE")
	if RenderingServer.get_rendering_device() == null:
		push_error("This fixture requires a desktop RenderingDevice.")
		quit(2)
		return
	var viewport := SubViewport.new()
	viewport.size = Vector2i(144, 112)
	viewport.own_world_3d = true
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	if route_case == "msaa":
		viewport.msaa_3d = Viewport.MSAA_2X
	root.add_child(viewport)

	var world := WorldEnvironment.new()
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color(0.07, 0.10, 0.15)
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color(0.8, 0.86, 1.0)
	env.ambient_light_energy = 0.35
	var probe := Probe.new()
	world.environment = env
	world.compositor = Compositor.new()
	world.compositor.compositor_effects = [probe]
	viewport.add_child(world)
	if route_case == "effects":
		env.ssao_enabled = true
		env.ssr_enabled = true
		var reflection := ReflectionProbe.new()
		reflection.size = Vector3(10, 8, 10)
		viewport.add_child(reflection)

	var camera := Camera3D.new()
	viewport.add_child(camera)
	camera.look_at_from_position(Vector3(2.6, 2.2, 4.0), Vector3(0, 0.5, 0))
	camera.make_current()
	var plane := PlaneMesh.new()
	plane.size = Vector2(8, 8)
	add_mesh(viewport, plane, Vector3.ZERO, Color(0.40, 0.43, 0.49))
	add_mesh(viewport, SphereMesh.new(), Vector3(0.8, 0.5, 0), Color(0.9, 0.3, 0.14))
	add_mesh(viewport, BoxMesh.new(), Vector3(-0.7, 0.5, 0), Color(0.13, 0.77, 0.45))
	add_mesh(viewport, BoxMesh.new(), Vector3(0, 0.5, 1.4), Color(0.18, 0.41, 0.95, 0.35))

	var sun := DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-62, -22, 0)
	sun.shadow_enabled = true
	viewport.add_child(sun)
	var lamp := OmniLight3D.new()
	lamp.position = Vector3(1.4, 1.3, 1.2)
	lamp.light_color = Color(0.9, 0.75, 0.3)
	lamp.shadow_enabled = true
	viewport.add_child(lamp)
	var spot := SpotLight3D.new()
	viewport.add_child(spot)
	spot.look_at_from_position(Vector3(-2.3, 3.0, 2.0), Vector3.ZERO)
	spot.shadow_enabled = true

	var requested := int(ProjectSettings.get_setting("rendering/renderer/forward_plus/opaque_shading", 0)) == 1
	var expect_covered := requested and route_case != "msaa"
	for i in 48:
		await process_frame
	await RenderingServer.frame_post_draw
	var pixels := viewport.get_texture().get_image()
	var got_color := pixels != null and not pixels.is_empty() and pixels.get_pixel(72, 56) != pixels.get_pixel(0, 0)
	var passed := probe.checked and got_color and probe.covered == expect_covered
	print("Deferred route ", route_case, ": expected=", expect_covered, " gbuffer=", probe.covered, " color=", got_color)
	quit(0 if passed else 1)
