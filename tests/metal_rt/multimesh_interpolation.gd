# Exercise a static MultiMesh before and after enabling physics interpolation.
extends SceneTree

var failed := false


func check(mesh: MultiMesh, expected: PackedFloat32Array, stage: String) -> void:
	if mesh.buffer != expected:
		push_error("MultiMesh %s, format %d" % [stage, mesh.transform_format])
		failed = true


func _initialize() -> void:
	physics_interpolation = true
	run.call_deferred()


func settle() -> void:
	# Let the interpolation list drain and the renderer publish the final pose.
	for i in 3:
		await physics_frame
	await RenderingServer.frame_post_draw


func run() -> void:
	for is_3d in [false, true]:
		var mesh := MultiMesh.new()
		mesh.transform_format = MultiMesh.TRANSFORM_3D if is_3d else MultiMesh.TRANSFORM_2D
		mesh.use_colors = true
		mesh.use_custom_data = true
		mesh.instance_count = 3
		var stride := 20 if is_3d else 16
		var initial := PackedFloat32Array()
		initial.resize(stride * mesh.instance_count)
		for index in mesh.instance_count:
			var base := index * stride
			initial[base] = 1
			initial[base + 5] = 1
			if is_3d:
				initial[base + 10] = 1
			initial[base + 3] = index
			initial[base + stride - 8] = 0.5
			initial[base + stride - 1] = 0.25
		mesh.buffer = initial
		mesh.reset_instance_physics_interpolation(2)
		mesh.reset_instances_physics_interpolation()
		check(mesh, initial, "static reset")

		# A buffer pair is valid even without setting the interpolation flag.
		await physics_frame
		var second := initial.duplicate()
		second[stride + 3] = 7
		mesh.set_buffer_interpolated(second, initial)
		await settle()
		check(mesh, second, "explicit pair")

		# A fresh static allocation has no history to reuse.
		mesh.instance_count = 0
		mesh.instance_count = 3
		mesh.buffer = initial
		await physics_frame
		RenderingServer.multimesh_set_physics_interpolated(mesh.get_rid(), true)
		if is_3d:
			mesh.set_instance_transform(1, Transform3D(Basis.IDENTITY, Vector3(7, 0, 0)))
		else:
			mesh.set_instance_transform_2d(1, Transform2D(0, Vector2(7, 0)))
		mesh.reset_instance_physics_interpolation(1)
		await settle()
		check(mesh, second, "enabled after static data")

		await physics_frame
		mesh.instance_count = 0
		mesh.instance_count = 3
		mesh.buffer = initial
		mesh.reset_instances_physics_interpolation()
		await settle()
		check(mesh, initial, "resize while enabled")
		RenderingServer.multimesh_set_physics_interpolated(mesh.get_rid(), false)
		mesh.buffer = second
		await settle()
		check(mesh, second, "static again")
	print("MultiMesh interpolation passed=", not failed)
	quit(int(failed))
