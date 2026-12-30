# Run with -s on a ray tracing device. This check also runs without TOOLS_ENABLED.
extends SceneTree

var failed := false


func _initialize() -> void:
	run.call_deferred()


func expect_instances(expected: int) -> void:
	# Allow the render thread and the viewport counters to catch up.
	for frame in 8:
		await process_frame
		RenderingServer.force_draw(false)
	var count := root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TLAS_INSTANCES)
	print("TLAS entries ", count, " expected ", expected)
	if count != expected:
		push_error("Unexpected active TLAS instance count")
		failed = true


func run() -> void:
	root.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	var camera := Camera3D.new()
	camera.environment = Environment.new()
	camera.environment.pathtracing_enabled = true
	root.add_child(camera)
	var first := MeshInstance3D.new()
	first.mesh = BoxMesh.new()
	first.position = Vector3(-0.8, 0.0, -4.0)
	root.add_child(first)
	await expect_instances(1)
	await expect_instances(1)
	var second := MeshInstance3D.new()
	second.mesh = first.mesh
	second.position = Vector3(0.8, 0.0, -4.0)
	root.add_child(second)
	await expect_instances(2)
	second.hide()
	await expect_instances(1)
	camera.environment.pathtracing_enabled = false
	await expect_instances(0)
	quit(int(failed))
