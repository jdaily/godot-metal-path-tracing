# A shared batch must keep its surfaces when another node overrides one.
# Compare raster, raw path tracing and the legacy duplicated mesh control.
extends SceneTree

var failed := false
var trace := "--trace" in OS.get_cmdline_user_args()
var copies := "--copy" in OS.get_cmdline_user_args()
var camera: Camera3D
var left: MultiMeshInstance3D
var right: MultiMeshInstance3D
var shared: MultiMesh
var red := StandardMaterial3D.new()
var green := StandardMaterial3D.new()
var blue := StandardMaterial3D.new()


func _initialize() -> void:
	run.call_deferred()


func check(valid: bool, message: String) -> void:
	if not valid:
		failed = true
		push_error(message)


func batch(source: Mesh) -> MultiMesh:
	var data := MultiMesh.new()
	data.transform_format = MultiMesh.TRANSFORM_3D
	data.mesh = source
	data.instance_count = 1
	data.set_instance_transform(0, Transform3D.IDENTITY)
	return data


func snapshot(stage: String, expected: Array) -> void:
	for i in 8:
		await RenderingServer.frame_post_draw
	var image := root.get_texture().get_image()
	var colors := []
	for node in [left, right]:
		for height in [0.55, -0.55]:
			var at := Vector2i(camera.unproject_position(node.position + Vector3.UP * height))
			var color := image.get_pixelv(at)
			var channel: int = expected[colors.size()]
			if channel < 0:
				check(color.v - minf(color.r, minf(color.g, color.b)) < 0.1, "Expected the neutral background at " + stage)
			else:
				check(color[channel] > maxf(color[(channel + 1) % 3], color[(channel + 2) % 3]) + 0.15, "Incorrect color at " + stage)
			colors.append(color)
	if trace:
		var count := root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TLAS_INSTANCES)
		check(count == 4 - expected.count(-1), "Incorrect traced surface count at " + stage + ", got " + str(count))
	print("SURFACE ", stage, " ", colors)
	var folder := OS.get_environment("GODOT_MRT_ARTIFACT_DIR")
	if not folder.is_empty():
		check(image.save_png(folder.path_join(stage + ".png")) == OK, "Save " + stage)


func run() -> void:
	camera = Camera3D.new()
	camera.environment = Environment.new()
	camera.environment.background_mode = Environment.BG_COLOR
	camera.environment.background_color = Color(0.06, 0.06, 0.06)
	camera.environment.pathtracing_enabled = trace
	camera.environment.pathtracing_max_bounces = 2
	camera.environment.pathtracing_denoiser = 0
	camera.position.z = 3
	root.add_child(camera)
	var light := DirectionalLight3D.new()
	root.add_child(light)
	red.albedo_color = Color.RED
	green.albedo_color = Color.GREEN
	blue.albedo_color = Color.BLUE
	var source := ArrayMesh.new()
	var alternate := ArrayMesh.new()
	for i in 2:
		var quad := QuadMesh.new()
		quad.center_offset.y = 0.55 if i == 0 else -0.55
		var arrays := quad.get_mesh_arrays()
		source.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		alternate.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		source.surface_set_material(i, red if i == 0 else green)
		alternate.surface_set_material(i, green if i == 0 else red)
	shared = batch(source)
	left = MultiMeshInstance3D.new()
	left.position.x = -0.6
	left.multimesh = shared
	root.add_child(left)
	right = MultiMeshInstance3D.new()
	right.position.x = 0.6
	right.multimesh = shared
	root.add_child(right)
	await snapshot("original", [0, 1, 0, 1])
	if copies:
		var variant := source.duplicate() as ArrayMesh
		variant.surface_set_material(1, blue)
		right.multimesh = batch(variant)
	else:
		right.call("set_surface_override_material", 1, blue)
		check(right.call("get_surface_override_material", 1) == blue, "Missing override")
		check(left.call("get_surface_override_material", 1) == null, "Leaked override")
	await snapshot("override", [0, 1, 0, 2])
	right.material_override = green
	await snapshot("whole", [0, 1, 1, 1])
	right.material_override = null
	await snapshot("visible_again", [0, 1, 0, 2])
	if copies:
		right.multimesh = shared
	else:
		right.call("set_surface_override_material", 1, null)
	await snapshot("restored", [0, 1, 0, 1])
	if not copies:
		var transparent := StandardMaterial3D.new()
		transparent.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
		transparent.albedo_color = Color(0.0, 0.0, 1.0, 0.0)
		right.call("set_surface_override_material", 1, transparent)
		await snapshot("transparent", [0, 1, 0, -1])
		right.call("set_surface_override_material", 1, null)
		right.call("set_surface_override_material", 0, blue)
		shared.mesh = alternate
		right.multimesh = shared
		await snapshot("same_batch", [1, 0, 2, 0])
		shared.mesh = source
		right.multimesh = batch(source)
		check(right.call("get_surface_override_material", 0) == null, "Stale material on new batch")
		await snapshot("new_batch", [0, 1, 0, 1])
	check(shared.mesh == source and source.surface_get_material(1) == green, "Original mesh was changed")
	print("MultiMesh overrides passed=", not failed)
	quit(int(failed))
