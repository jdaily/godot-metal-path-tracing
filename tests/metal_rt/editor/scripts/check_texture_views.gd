# Run under Metal validation with --path tests/metal_rt/editor -s res://scripts/check_texture_views.gd.
extends SceneTree

var failed := false
var shader: RID
var pipeline: RID
var sampler: RID
var result: RID


func check(ok: bool, label: String) -> void:
	if not ok:
		push_error(label)
		failed = true


func sample_view(rd: RenderingDevice, image: RID) -> PackedByteArray:
	var texture := RDUniform.new()
	texture.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
	texture.add_id(sampler)
	texture.add_id(image)
	var output := RDUniform.new()
	output.binding = 1
	output.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	output.add_id(result)
	var bindings := rd.uniform_set_create([texture, output], shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	rd.compute_list_dispatch(commands, 16, 16, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	rd.free_rid(bindings)
	return rd.buffer_get_data(result)


func verify(rd: RenderingDevice, original: int, alias: int) -> void:
	var image := Image.create_empty(128, 128, true, Image.FORMAT_RGBA8)
	for y in 128:
		for x in 128:
			image.set_pixel(x, y, Color8(x * 2, y * 2, x ^ y, 255 - y))
	image.generate_mipmaps()
	var pixels := image.get_data()
	var changed := pixels.duplicate()
	changed[0] ^= 255
	changed[-1] ^= 255
	var format := RDTextureFormat.new()
	format.format = original
	format.width = 128
	format.height = 128
	format.mipmaps = image.get_mipmap_count() + 1
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_CAN_UPDATE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	format.add_shareable_format(original)
	format.add_shareable_format(alias)
	var view := RDTextureView.new()
	view.format_override = alias
	var swizzle := RDTextureView.new()
	swizzle.format_override = alias
	swizzle.swizzle_r = RenderingDevice.TEXTURE_SWIZZLE_B
	swizzle.swizzle_b = RenderingDevice.TEXTURE_SWIZZLE_R
	var expected: Array[PackedByteArray] = []
	for mixed in [false, true]:
		# The mixed control always needs PixelFormatView, including on the new path.
		if mixed:
			format.add_shareable_format(RenderingDevice.DATA_FORMAT_R32_UINT)
		var base := rd.texture_create(format, RDTextureView.new(), [pixels])
		check(base.is_valid(), "base texture")
		if not base.is_valid():
			return
		var color := rd.texture_create_shared(view, base)
		var swapped := rd.texture_create_shared(swizzle, base)
		check(color.is_valid() and swapped.is_valid(), "linear/sRGB and swizzled views")
		if failed:
			rd.free_rid(base)
			return
		var raw := RID()
		if mixed:
			var bits := RDTextureView.new()
			bits.format_override = RenderingDevice.DATA_FORMAT_R32_UINT
			raw = rd.texture_create_shared(bits, base)
			check(raw.is_valid(), "different layout")
		rd.submit()
		rd.sync()
		for pass_index in 2:
			if pass_index:
				check(rd.texture_update(base, 0, changed) == OK, "update")
				rd.submit()
				rd.sync()
			var source := changed if pass_index else pixels
			for texture in [base, color, swapped, raw]:
				if texture.is_valid():
					check(rd.texture_get_data(texture, 0) == source, "all mip bytes preserved")
			var index := pass_index * 3
			for texture in [base, color, swapped]:
				var sampled := sample_view(rd, texture)
				check(sampled.size() == 128 * 128 * 32, "full sample buffer")
				if mixed:
					check(sampled == expected[index], "identical sampled floats")
				else:
					expected.append(sampled)
				index += 1
		rd.free_rid(base)
	check(expected.size() == 6 and expected[0] != expected[1] and expected[1] != expected[2] and expected[0] != expected[3], "distinct transfer, swizzle and update results")
	print("Texture views ", original, " to ", alias, " bytes=", pixels.size(), " passed=", not failed)


func _initialize() -> void:
	var rd := RenderingServer.create_local_rendering_device()
	if not rd:
		push_error("A local Metal rendering device is required")
		quit(1)
		return
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D material;
layout(set = 0, binding = 1, std430) writeonly buffer Output { vec4 samples[]; };
void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	int offset = 2 * (pixel.y * 128 + pixel.x);
	samples[offset] = texelFetch(material, pixel, 0);
	vec2 uv = (vec2(pixel) + vec2(0.25, 0.75)) / 128.0;
	float lod = float((pixel.x + pixel.y) % 29) * 0.25;
	samples[offset + 1] = textureLod(material, uv, lod);
}
"""
	shader = rd.shader_create_from_spirv(rd.shader_compile_spirv_from_source(source))
	if not shader.is_valid():
		push_error("Failed to create sampling shader")
		rd.free()
		quit(1)
		return
	pipeline = rd.compute_pipeline_create(shader)
	var state := RDSamplerState.new()
	state.mag_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	state.min_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	state.mip_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	state.max_lod = 7.0
	sampler = rd.sampler_create(state)
	result = rd.storage_buffer_create(128 * 128 * 32)
	verify(rd, RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM, RenderingDevice.DATA_FORMAT_R8G8B8A8_SRGB)
	verify(rd, RenderingDevice.DATA_FORMAT_R8G8B8A8_SRGB, RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM)
	rd.free_rid(result)
	rd.free_rid(sampler)
	rd.free_rid(shader)
	rd.free()
	quit(int(failed))
