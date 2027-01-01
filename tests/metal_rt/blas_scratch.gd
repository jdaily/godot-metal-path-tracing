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
	var vertices := PackedFloat32Array([0, 0, 0, 1, 0, 0, 0, 1, 0]).to_byte_array()
	var geom := RDAccelerationStructureGeometry.new()
	geom.vertex_buffer = rd.vertex_buffer_create(vertices.size(), vertices, RenderingDevice.BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT)
	geom.vertex_format = RenderingDevice.DATA_FORMAT_R32G32B32_SFLOAT
	geom.vertex_stride = 12
	geom.vertex_count = 3
	drain(rd)
	var base := buffers(rd)
	var fixed := rd.blas_create([geom], 0)
	check(fixed.is_valid(), "Create static BLAS")
	check(rd.blas_build(fixed) == OK, "First build")
	var scratch := buffers(rd) - base
	check(scratch > 0, "Build needs scratch")
	check(rd.blas_build(fixed) == OK, "Second build in flight")
	check(buffers(rd) == base + 2 * scratch, "Scratch must be separate for outstanding builds")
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
	check(retained > base and buffers(rd) == retained, "Keep scratch available for refit")
	check(rd.blas_build(dynamic) == OK, "Rebuild update-capable BLAS")
	check(buffers(rd) == retained, "Reuse attached scratch")
	rd.free_rid(dynamic)
	drain(rd)
	check(buffers(rd) == base, "Release attached scratch once")
	rd.free_rid(geom.vertex_buffer)
	drain(rd)
	rd.free()
	print("BLAS scratch passed=", not failed, " static=", scratch, " retained=", retained - base)
	quit(1 if failed else 0)
