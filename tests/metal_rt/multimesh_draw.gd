# Render a MultiMesh after culling, replacement, resizing and a shadow-only draw.
extends SceneTree

var failed := false


func _initialize() -> void:
	run.call_deferred()


func check(stage: String, left: bool, right: bool, shadow := false) -> void:
	for i in 3:
		await RenderingServer.frame_post_draw
	var image := root.get_texture().get_image()
	var a := image.get_pixel(image.get_width() >> 2, image.get_height() >> 1)
	var b := image.get_pixel((3 * image.get_width()) >> 2, image.get_height() >> 1)
	var floor_color := image.get_pixel(image.get_width() >> 1, image.get_height() >> 1)
	var first := a.r - a.g > 0.15
	var second := b.r - b.g > 0.15
	if shadow:
		first = a.r < floor_color.r * 0.6
		second = b.r < floor_color.r * 0.6
	print("MULTIMESH ", stage, " ", a, " ", b, " ", floor_color)
	if first != left or second != right or floor_color.r < 0.2:
		push_error("Incorrect MultiMesh draw at %s" % stage)
		failed = true
	var folder := OS.get_environment("GODOT_MRT_ARTIFACT_DIR")
	if not folder.is_empty():
		if image.save_png(folder.path_join("multimesh_draw_" + stage + ".png")) != OK:
			failed = true


func run() -> void:
	if root.size.x != root.size.y:
		push_error("Run with --resolution 256x256")
		quit(1)
		return
	var camera := Camera3D.new()
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = 4.0
	camera.position.z = 5.0
	camera.far = 12.0
	root.add_child(camera)
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.directional_shadow_max_distance = 12.0
	root.add_child(light)
	var floor_mesh := QuadMesh.new()
	floor_mesh.size = Vector2(4, 4)
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.position.z = -1.5
	root.add_child(floor_node)
	var box := BoxMesh.new()
	var material := StandardMaterial3D.new()
	material.albedo_color = Color.RED
	box.material = material
	var mesh := MultiMesh.new()
	mesh.transform_format = MultiMesh.TRANSFORM_3D
	mesh.mesh = box
	mesh.instance_count = 1
	var left := Transform3D(Basis.IDENTITY, Vector3(-1, 0, 0))
	var right := Transform3D(Basis.IDENTITY, Vector3(1, 0, 0))
	mesh.set_instance_transform(0, left)
	var node := MultiMeshInstance3D.new()
	node.multimesh = mesh
	node.position.x = 20
	root.add_child(node)
	await check("culled", false, false)
	node.position.x = 0
	await check("opaque", true, false)
	mesh.instance_count = 0
	mesh.instance_count = 2
	mesh.set_instance_transform(0, right)
	mesh.set_instance_transform(1, left)
	await check("resized", true, true)
	mesh.visible_instance_count = 1
	await check("first_only", false, true)
	# An explicit count would clamp to zero on the next resize.
	mesh.visible_instance_count = -1
	node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	mesh.instance_count = 0
	mesh.instance_count = 1
	mesh.set_instance_transform(0, left)
	await check("shadow_only", true, false, true)
	node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	material.albedo_color = Color(1, 0, 0, 0.75)
	mesh.instance_count = 0
	mesh.instance_count = 1
	mesh.set_instance_transform(0, right)
	await check("transparent", false, true)
	print("MultiMesh raster passes passed=", not failed)
	quit(int(failed))
