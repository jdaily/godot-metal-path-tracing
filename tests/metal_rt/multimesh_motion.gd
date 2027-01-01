# Run with --path tests/metal_rt --rendering-driver metal -s multimesh_motion.gd.
# Check both GPU motion slots against the CPU data, including untouched regions.
extends SceneTree

signal readback(bytes: PackedByteArray)

func read_buffer(mesh: RID) -> void:
	var buffer := RenderingServer.multimesh_get_buffer_rd_rid(mesh)
	var bytes := RenderingServer.get_rendering_device().buffer_get_data(buffer)
	readback.emit.call_deferred(bytes)

func matches(mesh: MultiMesh, expected: PackedByteArray) -> bool:
	RenderingServer.call_on_render_thread(read_buffer.bind(mesh.get_rid()))
	var bytes: PackedByteArray = await readback
	return bytes == expected

func _initialize() -> void:
	run.call_deferred()

func run() -> void:
	if RenderingServer.get_current_rendering_driver_name() != "metal":
		push_error("This test requires Metal")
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
		if previous.size() != count * 20 * 4 or not await matches(mesh, previous):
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
