# Run with --path tests/metal_rt --rendering-driver metal -s query_motion.gd.
# Add -- --trace for the path tracer. The default uses raster Forward+.
# A pre-draw bounds query flushes dirty instances. A material override then
# dirties the instance a second time before the same draw. Both updates need
# the last rendered transform, including on consecutive moving frames.
extends SceneTree

class Motion extends CompositorEffect:
	var shader: RID
	var pipeline: RID
	var result: RID
	var velocity := Vector2.INF

	func _init() -> void:
		needs_motion_vectors = true
		effect_callback_type = EFFECT_CALLBACK_TYPE_POST_TRANSPARENT

	func _render_callback(_type: int, data: RenderData) -> void:
		var buffers := data.get_render_scene_buffers() as RenderSceneBuffersRD
		var rd := RenderingServer.get_rendering_device()
		if not shader.is_valid():
			var source := RDShaderSource.new()
			source.source_compute = """
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, rg16f) uniform readonly image2D motion;
layout(set = 0, binding = 1, std430) buffer Result { vec2 velocity; };
void main() {
	velocity = imageLoad(motion, imageSize(motion) / 2).xy;
}
"""
			shader = rd.shader_create_from_spirv(rd.shader_compile_spirv_from_source(source))
			pipeline = rd.compute_pipeline_create(shader)
			result = rd.storage_buffer_create(8)
		var texture := RDUniform.new()
		texture.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
		texture.add_id(buffers.get_velocity_texture())
		var sample := RDUniform.new()
		sample.binding = 1
		sample.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
		sample.add_id(result)
		var bindings := UniformSetCacheRD.get_cache(shader, 0, [texture, sample])
		var commands := rd.compute_list_begin()
		rd.compute_list_bind_compute_pipeline(commands, pipeline)
		rd.compute_list_bind_uniform_set(commands, bindings, 0)
		rd.compute_list_dispatch(commands, 1, 1, 1)
		rd.compute_list_end()
		var values := rd.buffer_get_data(result).to_float32_array()
		velocity = Vector2(values[0], values[1])

	func release() -> void:
		var rd := RenderingServer.get_rendering_device()
		if result.is_valid():
			rd.free_rid(result)
			rd.free_rid(shader)

func _initialize() -> void:
	run.call_deferred()

func refresh(box: MeshInstance3D) -> void:
	RenderingServer.instances_cull_aabb(AABB(-Vector3.ONE * 8, Vector3.ONE * 16), box.get_world_3d().scenario)
	box.material_override = StandardMaterial3D.new()

func run() -> void:
	var trace := "--trace" in OS.get_cmdline_user_args()
	if not RenderingServer.get_rendering_device():
		push_error("This test requires a rendering device")
		quit(1)
		return
	var camera := Camera3D.new()
	var motion := Motion.new()
	var compositor := Compositor.new()
	compositor.compositor_effects = [motion]
	camera.compositor = compositor
	camera.environment = Environment.new()
	if trace:
		camera.environment.set("pathtracing_enabled", true)
		camera.environment.set("pathtracing_denoiser", 0)
		camera.environment.set("pathtracing_samples_per_pixel", 1)
		camera.environment.set("pathtracing_max_bounces", 2)
	root.add_child(camera)
	var box := MeshInstance3D.new()
	box.mesh = BoxMesh.new()
	box.position = Vector3(-0.2, 0, -3)
	root.add_child(box)
	for i in 5:
		await RenderingServer.frame_post_draw
	var moves: Array[Vector2] = []
	for step in 6:
		await process_frame
		box.position.x = -box.position.x
		if step >= 2:
			RenderingServer.frame_pre_draw.connect(refresh.bind(box), CONNECT_ONE_SHOT)
		await RenderingServer.frame_post_draw
		moves.append(motion.velocity)
	print("Motion with and without pre-draw query: ", moves)
	var passed := moves[0].is_finite() and absf(moves[0].x) > 0.01 and moves[0].is_equal_approx(-moves[1])
	for i in range(2, moves.size()):
		passed = passed and moves[i] == moves[i % 2]
	if trace:
		var key := ClassDB.class_get_integer_constant("Viewport", "RENDER_INFO_RT_TLAS_INSTANCES")
		passed = passed and root.get_render_info(Viewport.RENDER_INFO_TYPE_VISIBLE, key) == 1
	await process_frame
	box.position.x = -box.position.x
	RenderingServer.instance_teleport(box.get_instance())
	RenderingServer.frame_pre_draw.connect(refresh.bind(box), CONNECT_ONE_SHOT)
	await RenderingServer.frame_post_draw
	print("After teleport: ", motion.velocity)
	passed = passed and motion.velocity.is_zero_approx()
	camera.compositor = null
	RenderingServer.call_on_render_thread(motion.release)
	if not passed:
		push_error("Bounds query changed the motion vectors")
	quit(0 if passed else 1)
