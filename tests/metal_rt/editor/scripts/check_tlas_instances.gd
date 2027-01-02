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


func expect_pending_build() -> void:
	# A new shader can miss the first hit-group bundle. Its box still
	# builds immediately, then reuses the same BLAS when it joins the TLAS.
	var shader := Shader.new()
	shader.code = """
shader_type spatial;
uniform vec3 tint = vec3(0.35, 0.7, 0.8);
void fragment() {
	ALBEDO = tint * (0.5 + 0.5 * UV.x);
	ROUGHNESS = 0.43;
}
"""
	var material := ShaderMaterial.new()
	material.shader = shader
	var box := MeshInstance3D.new()
	box.mesh = BoxMesh.new()
	box.material_override = material
	box.position = Vector3(0.8, 0.0, -4.0)
	root.add_child(box)
	var builds := 0
	var triangles := 0
	var instances := 0
	for frame in 300:
		await RenderingServer.frame_post_draw
		builds += root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_BLAS_BUILDS)
		triangles += root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TRIANGLES_BUILT)
		instances = root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, Viewport.RENDER_INFO_RT_TLAS_INSTANCES)
		if instances == 2 and frame >= 2:
			break
	print("New box builds ", builds, " triangles ", triangles, " entries ", instances)
	if builds != 1 or triangles != 12 or instances != 2:
		push_error("A newly visible box must account for one full build and 12 triangles")
		failed = true


func run() -> void:
	var check_builds := OS.has_feature("editor") and RenderingServer.get_current_rendering_driver_name() == "metal"
	if check_builds:
		ProjectSettings.set_setting("rendering/pathtracing/async_shader_compilation", false)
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
	if check_builds:
		await expect_pending_build()
	camera.environment.pathtracing_enabled = false
	await expect_instances(0)
	quit(int(failed))
