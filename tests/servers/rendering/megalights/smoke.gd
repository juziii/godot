extends SceneTree

func _initialize() -> void:
	call_deferred("_run")

func _mesh(mesh: Mesh, pos: Vector3, hue: Color, metallic: float) -> void:
	var material := StandardMaterial3D.new()
	material.albedo_color = hue
	material.metallic = metallic
	material.roughness = 0.55
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.material_override = material
	root.add_child(instance)
	instance.position = pos

func _run() -> void:
	var count := OS.get_environment("CZ_ML_LIGHTS").to_int()
	var frames := OS.get_environment("CZ_ML_FRAMES").to_int()
	var output := OS.get_environment("CZ_ML_OUT")
	var budget := int(ProjectSettings.get_setting("rendering/lights_and_shadows/megalights/samples", -1))
	if budget != OS.get_environment("CZ_ML_BUDGET").to_int() or count < 1 or frames < 1 or output.is_empty():
		printerr("CZ_ML_CONFIG_FAIL budget=", budget)
		quit(1)
		return
	if DisplayServer.get_name() == "headless" or RenderingServer.get_rendering_device() == null:
		printerr("CZ_ML requires a Forward+ rendering device")
		quit(1)
		return
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.08, 0.12, 0.20)
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	environment.ambient_light_energy = 0.05
	var world_env := WorldEnvironment.new()
	world_env.environment = environment
	root.add_child(world_env)

	var plane := PlaneMesh.new()
	plane.size = Vector2(10, 8)
	_mesh(plane, Vector3.ZERO, Color("#aca7b0"), 0.0)
	var cube := BoxMesh.new()
	cube.size = Vector3(0.93, 1.75, 0.93)
	_mesh(cube, Vector3(-1.1, 0.875, 0.2), Color("#ad9b83"), 0.0)
	var sphere := SphereMesh.new()
	sphere.radius = 0.72
	sphere.height = 1.44
	_mesh(sphere, Vector3(1.0, 0.72, -0.12), Color("#a8aebe"), 0.37)

	var rng := RandomNumberGenerator.new()
	rng.seed = 8315
	for i in range(count):
		var light: Light3D
		match i % 3:
			1:
				var spot := SpotLight3D.new()
				spot.spot_range = 10
				spot.spot_angle = 54
				light = spot
			2:
				var area := AreaLight3D.new()
				area.area_range = 10
				area.area_size = Vector2(1.10, 0.58)
				light = area
			_:
				var omni := OmniLight3D.new()
				omni.omni_range = 10
				light = omni
		root.add_child(light)
		var pos := Vector3(rng.randf_range(-3.7, 3.7), rng.randf_range(2.2, 4.5), rng.randf_range(-2.8, 3.0))
		light.look_at_from_position(pos, Vector3.ZERO)
		light.light_color = Color.from_hsv(fmod(i * 0.618034, 1), 0.55, 1.0)
		light.light_energy = (1.25 if i == 0 else (0.46 if i < 5 else 0.15)) * minf(1.0, 64.0 / count)
		light.shadow_enabled = i < 12 and i % 3 != 2
		if i >= 8 and i % 7 == 0:
			light.light_cull_mask = 2 # Excluded from layer-1 fixtures.

	var cam := Camera3D.new()
	root.add_child(cam)
	cam.look_at_from_position(Vector3(5.0, 5.1, 7.0), Vector3(0.0, 0.45, 0.0))
	cam.projection = Camera3D.PROJECTION_ORTHOGONAL
	cam.size = 7.1
	cam.make_current()
	for j in range(10):
		await RenderingServer.frame_post_draw

	var distinct := {}
	for f in range(frames):
		await RenderingServer.frame_post_draw
		var img := root.get_texture().get_image()
		if img == null or img.is_empty():
			printerr("CZ_ML empty readback")
			quit(2)
			return
		distinct[img.get_data().hex_encode().sha256_text()] = true
		if img.save_png(output.path_join("frame-%03d.png" % f)) != OK:
			printerr("CZ_ML could not write output")
			quit(2)
			return
	print("CZ_ML_PASS lights=%d budget=%d frames=%d distinct=%d adapter=%s" % [count, budget, frames, distinct.size(), RenderingServer.get_video_adapter_name()])
	quit(0)
