# Debug Metal, fixed sample and GODOT_MTL_RT_VIEW_TEXTURES=1. Compare each
# viewport with its own complete bindless table, including cache hits.
# Append -- --large-textures to cross the residency request threshold on first use.
# Append -- --coincident to test reflected hits at equal depth with both instance orders.
extends SceneTree

var failed := false
var coincident := "--coincident" in OS.get_cmdline_user_args()
var large_textures := "--large-textures" in OS.get_cmdline_user_args()
var grouped := OS.get_environment("GODOT_MTL_RT_GROUP_SHADE") == "1"
var secondary := grouped or OS.get_environment("GODOT_MTL_RT_COMPACT_SECONDARY") == "1" or OS.get_environment("GODOT_MTL_RT_SHORT_PAYLOAD") == "1"


func _initialize() -> void:
	run.call_deferred()


func check(ok: bool, message: String) -> void:
	if not ok:
		push_error(message)
		failed = true


func make_texture(color: Color) -> ImageTexture:
	var size := Vector2i(8192, 12288) if large_textures else Vector2i(512, 512)
	var image := Image.create_empty(size.x, size.y, true, Image.FORMAT_RGBA8)
	image.fill(color)
	image.generate_mipmaps()
	return ImageTexture.create_from_image(image)


func setup(view: Viewport, color: Color) -> StandardMaterial3D:
	# Use the fixture project's native pixels without temporal jitter.
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	view.scaling_3d_scale = 1.0
	view.use_debanding = false
	view.use_taa = false
	var camera := Camera3D.new()
	camera.environment = Environment.new()
	camera.environment.background_mode = Environment.BG_COLOR
	camera.environment.background_color = Color(0.1, 0.2, 0.3)
	camera.environment.pathtracing_enabled = true
	camera.environment.pathtracing_max_bounces = 2
	camera.environment.pathtracing_denoiser = 0
	view.add_child(camera)
	var light := DirectionalLight3D.new()
	view.add_child(light)
	var node := MeshInstance3D.new()
	node.mesh = BoxMesh.new()
	node.position.z = -2
	var material := StandardMaterial3D.new()
	material.albedo_texture = make_texture(color)
	node.material_override = material
	view.add_child(node)
	if secondary:
		# Mixed alpha selects the native secondary kernel. Use a window
		# with partial threadgroups to cover the padded lanes too.
		var cutout := MeshInstance3D.new()
		cutout.mesh = QuadMesh.new()
		cutout.position = Vector3(0.25, 0.0, -1.25)
		var alpha := StandardMaterial3D.new()
		alpha.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
		var mask := Image.create_empty(64, 64, false, Image.FORMAT_RGBA8)
		mask.fill(Color.TRANSPARENT)
		for x in 32:
			for y in 64:
				mask.set_pixel(2 * x, y, Color(0.2, 0.4, 0.6))
		alpha.albedo_texture = ImageTexture.create_from_image(mask)
		cutout.material_override = alpha
		view.add_child(cutout)
		if coincident:
			# Behind the camera, reflected rays see two plates at the
			# same distance. Swap their order between the viewports.
			for n in 2:
				var plate := MeshInstance3D.new()
				var plane := QuadMesh.new()
				plane.size = Vector2(2.5, 4.0)
				plate.mesh = plane
				plate.position = Vector3(1.9, 0.0, 0.5)
				plate.rotation.y = PI
				var surface := StandardMaterial3D.new()
				surface.emission_enabled = true
				surface.emission = Color(0.8, 0.1, 0.15) if n == 0 else Color(0.1, 0.5, 0.8)
				if (n == 0) == (view == root):
					surface.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
					surface.albedo_texture = alpha.albedo_texture
				plate.material_override = surface
				view.add_child(plate)
	return material


func capture(views: Array, reference: bool) -> Array:
	if grouped:
		OS.set_environment("GODOT_MTL_RT_REFERENCE_SHADE", "1" if reference else "0")
	if secondary:
		OS.set_environment("GODOT_MTL_RT_REFERENCE_SECONDARY", "2" if reference else "0")
	else:
		OS.set_environment("GODOT_MTL_RT_REFERENCE_TEXTURES", "1" if reference else "0")
	for i in 6:
		await RenderingServer.frame_post_draw
	var frames := []
	for view: Viewport in views:
		var count := view.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TLAS_INSTANCES)
		var expected := 2 if secondary else 1
		if coincident:
			expected += 2
		check(count == expected, "missing RT instance")
		var image := view.get_texture().get_image()
		image.convert(Image.FORMAT_RGB8)
		frames.append(image.get_data())
	return frames


func run() -> void:
	if not OS.has_feature("debug") or OS.get_environment("GODOT_MTL_RT_VIEW_TEXTURES") != "1" or OS.get_environment("GODOT_MRT_FIXED_SAMPLE") != "1":
		push_error("Use the editor with a fixed sample and viewport texture filtering")
		quit(1)
		return
	if coincident and not secondary:
		push_error("Use --coincident with an explicit secondary shader comparison")
		quit(1)
		return
	if secondary and OS.get_environment("GODOT_MTL_RT_COMPARE_SECONDARY") != "1":
		push_error("Enable the debug secondary reference when comparing secondary rays")
		quit(1)
		return
	var other := SubViewport.new()
	other.size = Vector2i(root.size)
	other.own_world_3d = true
	other.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(other)
	var left := setup(root, Color.RED)
	var right := setup(other, Color.BLUE)
	var original := left.albedo_texture
	var views := [root, other]
	var first := await capture(views, true)
	check(first[0] != first[1], "different textures must be visible")
	for i in 4:
		if i == 1:
			left.albedo_texture = make_texture(Color.GREEN)
		if i == 2:
			left.albedo_texture = original
		if i == 3:
			right.albedo_texture = make_texture(Color.YELLOW)
		var before := await capture(views, true)
		var filtered := await capture(views, false)
		var after := await capture(views, true)
		check(before == filtered and after == before, "filtered pixel mismatch at step " + str(i))
		check((before[0] != first[0]) == (i == 1), "first viewport failed switch or return")
		check((before[1] != first[1]) == (i == 3), "second viewport failed switch or return")
		print("Viewport textures ", i, " passed ", not failed)
	quit(int(failed))
