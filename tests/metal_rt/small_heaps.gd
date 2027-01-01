# Local Metal device. Compare GODOT_MTL_RT_SMALL_HEAPS=0 and 1 with native
# tracking. Append -- --stress to measure late small allocations under load.
extends SceneTree

var failed := false

func check(ok: bool, label: String) -> void:
	if not ok:
		push_error(label)
		failed = true

func drain(rd: RenderingDevice) -> void:
	rd.submit()
	rd.sync()

func allocate(rd: RenderingDevice, size: int) -> RID:
	return rd.storage_buffer_create(size, PackedByteArray(), 0, RenderingDevice.BUFFER_CREATION_DEVICE_ADDRESS_BIT)

func _initialize() -> void:
	var rd := RenderingServer.create_local_rendering_device()
	if not rd or not rd.has_feature(RenderingDevice.SUPPORTS_BUFFER_DEVICE_ADDRESS):
		push_error("A local Metal device with buffer addresses is required")
		if rd:
			rd.free()
		quit(1)
		return

	var stress := "--stress" in OS.get_cmdline_user_args()
	var fill := 32768 if stress else 2048
	var small := 16384 if stress else 1024
	var pool: Array[RID] = []
	var data := PackedByteArray()
	data.resize(96)
	drain(rd)
	var base := rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS)
	var device_base := rd.get_memory_usage(RenderingDevice.MEMORY_TOTAL)
	var begin := Time.get_ticks_usec()
	for i in fill:
		pool.append(allocate(rd, 4096))
	var first := rd.get_memory_usage(RenderingDevice.MEMORY_TOTAL)
	for i in small:
		pool.append(allocate(rd, 96))
	var peak := rd.get_memory_usage(RenderingDevice.MEMORY_TOTAL)
	var elapsed := Time.get_ticks_usec() - begin
	check(rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS) - base == fill * 4096 + small * 96, "Logical storage sizes")
	# Duplicate queries are idempotent. Some resources never have their
	# addresses queried. Retire either kind while its neighbours stay live.
	var addresses := {}
	for i in range(0, pool.size(), 5):
		var address := rd.buffer_get_device_address(pool[i])
		check(address != 0 and address == rd.buffer_get_device_address(pool[i]) and not addresses.has(address), "Unique live addresses")
		addresses[address] = true
		data.encode_u32(0, i + 1)
		check(rd.buffer_update(pool[i], 0, data.size(), data) == OK, "Upload")
	drain(rd)
	for i in range(1, pool.size(), 2):
		rd.free_rid(pool[i])
	drain(rd)
	for i in range(1, pool.size(), 2):
		pool[i] = allocate(rd, 96)
		data.encode_u32(0, i + 1)
		check(rd.buffer_update(pool[i], 0, data.size(), data) == OK, "Refill hole")
	drain(rd)
	for i in range(0, pool.size(), 505):
		check(rd.buffer_get_data(pool[i], 0, 4).decode_u32(0) == i + 1, "Survivor or replacement")
	for buffer in pool:
		rd.free_rid(buffer)
	drain(rd)
	check(rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS) == base, "Release storage exactly once")
	# Retirement happens after submission. Let a subsequent submission
	# commit the removals from the Metal address residency set.
	var retired := rd.get_memory_usage(RenderingDevice.MEMORY_TOTAL)
	drain(rd)
	# Also allow the engine to drain per-frame autoreleased objects.
	for _tick in 4:
		await process_frame
	print("Small heaps passed=", not failed, " fill_bytes=", first - device_base, " extra_bytes=", peak - first,
		" total_bytes=", peak - device_base, " retired_bytes=", retired - device_base, " end_bytes=", rd.get_memory_usage(RenderingDevice.MEMORY_TOTAL) - device_base,
		" create_us=", elapsed)
	rd.free()
	quit(1 if failed else 0)
