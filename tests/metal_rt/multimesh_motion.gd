# Run with --path tests/metal_rt --rendering-driver metal -s multimesh_motion.gd.
# Check both GPU motion slots against the CPU data, including untouched regions.
extends SceneTree

signal readback(bytes: PackedByteArray, allocated: int)

func read_buffer(mesh: RID) -> void:
	var rd := RenderingServer.get_rendering_device()
	var before := rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS)
	var buffer := RenderingServer.multimesh_get_buffer_rd_rid(mesh)
	var allocated := rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS) - before
	var bytes := rd.buffer_get_data(buffer)
	readback.emit.call_deferred(bytes, allocated)

func matches(mesh: MultiMesh, expected: PackedByteArray, first_access := false) -> bool:
	RenderingServer.call_on_render_thread(read_buffer.bind(mesh.get_rid()))
	var result: Array = await readback
	var deferred := OS.get_environment("GODOT_MTL_RT_DEFER_MULTIMESH") == "1"
	var expected_allocation := expected.size() if deferred and first_access else 0
	if result[1] != expected_allocation:
		push_error("Requested %d buffer bytes, expected %d" % [result[1], expected_allocation])
		return false
	return result[0] == expected

func _initialize() -> void:
	run.call_deferred()

func check_first_access() -> bool:
	# Keep the batch out of every draw list. Two edits touch different
	# 512-instance regions before the first direct GPU buffer request.
	root.use_taa = false
	await RenderingServer.frame_post_draw
	var mesh := MultiMesh.new()
	mesh.transform_format = MultiMesh.TRANSFORM_3D
	mesh.mesh = BoxMesh.new()
	mesh.instance_count = 513
	var zeros := PackedFloat32Array()
	zeros.resize(513 * 12)
	if mesh.buffer != zeros:
		return false
	for i in mesh.instance_count:
		mesh.set_instance_transform(i, Transform3D(Basis.IDENTITY, Vector3(i, 1, 2)))
	await RenderingServer.frame_post_draw
	root.use_taa = true
	await RenderingServer.frame_post_draw
	mesh.set_instance_transform(0, Transform3D(Basis.IDENTITY, Vector3(-3, 1, 2)))
	await RenderingServer.frame_post_draw
	var previous := mesh.buffer.to_byte_array()
	mesh.set_instance_transform(512, Transform3D(Basis.IDENTITY, Vector3(-7, 1, 2)))
	await RenderingServer.frame_post_draw
	var current := mesh.buffer.to_byte_array()
	if current == previous or not await matches(mesh, current + previous, true):
		return false
	if not await matches(mesh, current + previous):
		return false
	mesh.instance_count = 0
	mesh.instance_count = 513
	return await matches(mesh, zeros.to_byte_array(), true)

func run() -> void:
	if RenderingServer.get_current_rendering_driver_name() != "metal":
		push_error("This test requires Metal")
		quit(1)
		return
	if not await check_first_access():
		push_error("Unexpected MultiMesh data on first GPU access")
		quit(1)
		return
	for count: int in [1, 513]:
		root.use_taa = false
		await RenderingServer.frame_post_draw
		var mesh := MultiMesh.new()
		mesh.transform_format = MultiMesh.TRANSFORM_3D
		mesh.use_colors = true
		mesh.use_custom_data = true
		mesh.mesh = BoxMesh.new()
		mesh.instance_count = count
		for i in count:
			mesh.set_instance_transform(i, Transform3D(Basis.IDENTITY, Vector3(i, 1, 2)))
			mesh.set_instance_color(i, Color(0.5, 0.25, 1.0))
			mesh.set_instance_custom_data(i, Color(0.25, 0.5, 0.75))
		await RenderingServer.frame_post_draw
		var previous := mesh.buffer.to_byte_array()
		if previous.size() != count * 20 * 4 or not await matches(mesh, previous, true):
			push_error("Unexpected initial data for %d instances" % count)
			quit(1)
			return
		root.use_taa = true
		await RenderingServer.frame_post_draw
		for step in 2:
			var index := 0 if step == 0 else count - 1
			mesh.set_instance_transform(index, Transform3D(Basis.IDENTITY, Vector3(3, 4, step)))
			mesh.set_instance_color(index, Color(1.0, step, 0.5))
			mesh.set_instance_custom_data(index, Color(0.75, 0.25, step))
			await RenderingServer.frame_post_draw
			var current := mesh.buffer.to_byte_array()
			var slots := previous + current if step == 0 else current + previous
			if previous == current or not await matches(mesh, slots):
				push_error("Motion data mismatch for %d instances, step %d" % [count, step])
				quit(1)
				return
			previous = current
	print("MultiMesh motion history passed")
	quit()
