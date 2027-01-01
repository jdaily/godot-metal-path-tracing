# Local Metal device, one frame in flight. Run with --rendering-driver metal.
extends SceneTree

var failed := false

func check(ok: bool, label: String) -> void:
	if not ok:
		push_error(label)
		failed = true

func drain(rd: RenderingDevice) -> void:
	rd.submit()
	rd.sync()

func buffers(rd: RenderingDevice) -> int:
	return rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS)

func _initialize() -> void:
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null or not rd.has_feature(RenderingDevice.SUPPORTS_RAY_QUERY):
		push_error("A local Metal ray tracing device is required")
		if rd: rd.free()
		quit(1)
		return
	var shared := OS.get_environment("GODOT_MTL_RT_SHARED_SCRATCH") == "1" and OS.get_environment("GODOT_MTL_SYNC_MODE") == "none"
	var triangles := 2048 if "--large" in OS.get_cmdline_user_args() else 1
	var positions := PackedFloat32Array()
	for i in triangles:
		var x := float(i % 64)
		var y := floorf(float(i) / 64.0)
		positions.append_array(PackedFloat32Array([x, y, 0, x + 1, y, 0, x, y + 1, 0]))
	var vertices := positions.to_byte_array()
	var geom := RDAccelerationStructureGeometry.new()
	geom.vertex_buffer = rd.vertex_buffer_create(vertices.size(), vertices, RenderingDevice.BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT)
	geom.vertex_format = RenderingDevice.DATA_FORMAT_R32G32B32_SFLOAT
	geom.vertex_stride = 12
	geom.vertex_count = triangles * 3
	drain(rd)
	var base := buffers(rd)
	var fixed := rd.blas_create([geom], 0)
	check(fixed.is_valid(), "Create static BLAS")
	check(rd.blas_build(fixed) == OK, "First build")
	var scratch := buffers(rd) - base
	check(scratch > 0, "Build needs scratch")
	check(rd.blas_build(fixed) == OK, "Second build in flight")
	check(buffers(rd) == base + (1 if shared else 2) * scratch, "Scratch follows the selected encoder policy")
	drain(rd)
	check(buffers(rd) == base, "Retire scratch while BLAS stays alive")
	check(rd.blas_build(fixed) == OK, "Rebuild after retirement")
	check(buffers(rd) == base + scratch, "Reacquire the same allocation size")
	rd.free_rid(fixed)
	drain(rd)
	check(buffers(rd) == base, "Free immediately after recording")
	var dynamic := rd.blas_create([geom], RenderingDevice.ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT)
	check(dynamic.is_valid(), "Create update-capable BLAS")
	check(rd.blas_build(dynamic) == OK, "Build update-capable BLAS")
	var retained := buffers(rd)
	drain(rd)
	check(retained > base and buffers(rd) == (base if shared else retained), "Update-capable build lifetime")
	check(rd.blas_build(dynamic) == OK, "Rebuild update-capable BLAS")
	check(buffers(rd) == retained, "Rebuild with the same allocation size")
	rd.free_rid(dynamic)
	drain(rd)
	check(buffers(rd) == base, "Release attached scratch once")
	# Distinct BLASes may outlive their shared build scratch. Free half of
	# them before the fence and build the rest again in the next frame.
	var batch: Array[RID] = []
	for i in 128:
		var blas := rd.blas_create([geom], 0)
		check(blas.is_valid() and rd.blas_build(blas) == OK, "Record independent mesh build")
		batch.append(blas)
	var peak := buffers(rd) - base
	check(peak == scratch * (1 if shared else batch.size()), "Charge each live scratch allocation once")
	for i in 64:
		rd.free_rid(batch.pop_back())
	drain(rd)
	check(buffers(rd) == base, "First frame retired once")
	for blas in batch:
		check(rd.blas_build(blas) == OK, "Second batch")
		rd.free_rid(blas)
	drain(rd)
	check(buffers(rd) == base, "Second frame retired once")
	print("Batch builds=128 shared=", shared, " peak_scratch=", peak)
	rd.free_rid(geom.vertex_buffer)
	drain(rd)
	rd.free()
	print("BLAS scratch passed=", not failed, " static=", scratch, " retained=", retained - base)
	quit(1 if failed else 0)
