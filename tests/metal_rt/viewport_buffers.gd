# Exercise an HDR one-shot viewport and keep sampling its resolved texture.
# With -- --trace, compare the first sample of new views with two bounces
# and no temporal reconstruction. Use GODOT_MRT_FIXED_SAMPLE=1 in debug.
extends SceneTree

var failed := false
var trace := "--trace" in OS.get_cmdline_user_args()
var view := SubViewport.new()
var material := StandardMaterial3D.new()
var delay := 0


func _initialize() -> void:
	run.call_deferred()


func check(ok: bool, message: String) -> void:
	if not ok:
		push_error(message)
		failed = true


func texture_bytes() -> int:
	# The server's cached statistic still describes the preceding frame.
	return RenderingServer.get_rendering_device().get_memory_usage(RenderingDevice.MEMORY_TEXTURES)


func settle() -> void:
	for i in delay + 2:
		await RenderingServer.frame_post_draw


func release() -> void:
	RenderingServer.call("viewport_release_render_buffers", view.get_viewport_rid())


func shot(color: Color, stage: String) -> PackedByteArray:
	material.albedo_color = color
	view.render_target_update_mode = SubViewport.UPDATE_ONCE
	await RenderingServer.frame_post_draw
	if trace:
		check(view.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TLAS_INSTANCES) == 1, "Expected one traced box")
	var texture := view.get_texture()
	var rid := texture.get_rid()
	var image := texture.get_image()
	var center := image.get_pixelv(view.size / 2)
	var format := Image.FORMAT_RGBAH if view.transparent_bg else Image.FORMAT_RGBH
	check(image.get_size() == view.size and image.get_format() == format, "Missing HDR capture")
	check((center.r - center.g) * (color.r - color.g) > 0.1, "Missing color at " + stage)
	var before := image.get_data()
	var displayed := root.get_texture().get_image()
	var sample := displayed.get_pixelv(displayed.get_size() / 2)
	check((sample.r - sample.g) * (color.r - color.g) > 0.1, "Missing displayed color at " + stage)
	var used := texture_bytes()
	release()
	release()
	await settle()
	var freed := used - texture_bytes()
	check(freed >= view.size.x * view.size.y * 8, "Missing color buffer release at " + stage)
	check(texture.get_rid() == rid and view.get_texture().get_rid() == rid, "Viewport texture changed")
	check(texture.get_image().get_data() == before, "Resolved texture changed at " + stage)
	check(root.get_texture().get_image().get_data() == displayed.get_data(), "Sampling changed at " + stage)
	print("VIEWPORT ", stage, " released_bytes=", freed, " size=", view.size, " center=", center)
	return before


func run() -> void:
	if not RenderingServer.has_method("viewport_release_render_buffers") or RenderingServer.get_rendering_device() == null:
		push_error("Requires the viewport release API and RenderingDevice")
		quit(1)
		return
	delay = RenderingServer.get_rendering_device().get_frame_delay()
	view.size = Vector2i(512, 296)
	view.own_world_3d = true
	view.use_hdr_2d = true
	view.use_taa = false
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	view.render_target_update_mode = SubViewport.UPDATE_DISABLED
	root.add_child(view)
	release()
	var preview := TextureRect.new()
	preview.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
	preview.texture = view.get_texture()
	root.add_child(preview)
	preview.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	var camera := Camera3D.new()
	camera.environment = Environment.new()
	camera.environment.background_mode = Environment.BG_COLOR
	camera.environment.background_color = Color(0.1, 0.2, 0.3)
	camera.environment.pathtracing_enabled = trace
	camera.environment.pathtracing_max_bounces = 2
	camera.environment.pathtracing_denoiser = 0
	view.add_child(camera)
	var light := DirectionalLight3D.new()
	view.add_child(light)
	var node := MeshInstance3D.new()
	node.mesh = BoxMesh.new()
	node.position.z = -2
	material.albedo_color = Color.RED
	node.material_override = material
	view.add_child(node)
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	await settle()
	var active := texture_bytes()
	release()
	await settle()
	check(texture_bytes() >= active, "Live viewport unexpectedly lost buffers")
	view.render_target_update_mode = SubViewport.UPDATE_DISABLED
	release()
	await settle()
	var first := await shot(Color.RED, "first")
	var second := await shot(Color.GREEN, "green")
	var third := await shot(Color.RED, "return")
	check(first != second and first == third, "Color change or return mismatch")
	view.size = Vector2i(384, 224)
	view.transparent_bg = true
	await settle()
	await shot(Color.GREEN, "resize")
	preview.queue_free()
	view.queue_free()
	await settle()
	print("Viewport buffers passed=", not failed, " traced=", trace)
	quit(int(failed))
