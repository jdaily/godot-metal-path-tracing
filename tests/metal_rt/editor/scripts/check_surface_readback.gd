# Exercise the normal RenderingServer surface accessors on a real Metal device.
# Run with GODOT_MTL_BATCH_READBACK=0 and 1, and compare the printed hashes.
extends SceneTree

var failed := false
var digest := HashingContext.new()


func _initialize() -> void:
	run.call_deferred()


func check(ok: bool, label: String) -> void:
	if not ok:
		failed = true
		push_error(label)


func inspect(mesh: ArrayMesh, expected: PackedVector3Array, animated: bool) -> void:
	var arrays := mesh.surface_get_arrays(0)
	check(arrays[Mesh.ARRAY_VERTEX] == expected, "Vertex readback after update")
	check(arrays[Mesh.ARRAY_INDEX] == PackedInt32Array([0, 1, 2, 1, 2, 0, 2, 0, 1]), "Odd number of 16-bit indices")
	check(arrays[Mesh.ARRAY_TEX_UV][2] == Vector2(0, 1), "UV data")
	var imported := ImporterMesh.from_mesh(mesh)
	check(imported.get_surface_arrays(0) == arrays, "Reimported arrays")
	check(imported.get_blend_shape_count() == int(animated), "Blend shape count")
	if animated:
		var shape := mesh.surface_get_blend_shape_arrays(0)[0]
		check(imported.get_surface_blend_shape_arrays(0, 0) == shape, "Blend shape readback")
		check(shape[Mesh.ARRAY_VERTEX][1] == Vector3(2, 0, 0), "Blend target")
		check(arrays[Mesh.ARRAY_BONES][4] == 1 and arrays[Mesh.ARRAY_WEIGHTS][4] == 1.0, "Skin data")
		check(imported.get_surface_lod_count(0) == 1, "LOD count")
		check(imported.get_surface_lod_indices(0, 0) == PackedInt32Array([0, 2, 1]), "LOD indices")
		digest.update(var_to_bytes(shape))
	digest.update(var_to_bytes(arrays))


func run() -> void:
	digest.start(HashingContext.HASH_SHA256)
	for animated in [false, true]:
		var mesh := ArrayMesh.new()
		var arrays := []
		arrays.resize(Mesh.ARRAY_MAX)
		var vertices := PackedVector3Array([Vector3.ZERO, Vector3.RIGHT, Vector3.UP])
		arrays[Mesh.ARRAY_VERTEX] = vertices
		arrays[Mesh.ARRAY_NORMAL] = PackedVector3Array([Vector3.BACK, Vector3.BACK, Vector3.BACK])
		arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([Vector2.ZERO, Vector2.RIGHT, Vector2.DOWN])
		arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 1, 2, 0, 2, 0, 1])
		var shapes: Array[Array] = []
		var lods := {}
		if animated:
			mesh.add_blend_shape("stretch")
			arrays[Mesh.ARRAY_BONES] = PackedInt32Array([0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0])
			arrays[Mesh.ARRAY_WEIGHTS] = PackedFloat32Array([1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0])
			var shape := []
			shape.resize(Mesh.ARRAY_MAX)
			shape[Mesh.ARRAY_VERTEX] = PackedVector3Array([Vector3.ZERO, 2 * Vector3.RIGHT, Vector3.UP])
			shape[Mesh.ARRAY_NORMAL] = arrays[Mesh.ARRAY_NORMAL]
			shapes.append(shape)
			lods[2.0] = PackedInt32Array([0, 2, 1])
		mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays, shapes, lods)
		inspect(mesh, vertices, animated)
		vertices[0] = Vector3(0, 0, 0.25)
		mesh.surface_update_vertex_region(0, 0, vertices.to_byte_array())
		inspect(mesh, vertices, animated)
	# Oversized surfaces keep the sequential path. Check the very end of
	# both buffers so a truncated copy cannot satisfy the test.
	var large := ArrayMesh.new()
	var data := []
	data.resize(Mesh.ARRAY_MAX)
	var points := PackedVector3Array()
	points.resize(300000)
	points[-1] = Vector3(2, 1, 3)
	var uvs := PackedVector2Array()
	uvs.resize(points.size())
	uvs[-1] = Vector2(0.75, 0.25)
	data[Mesh.ARRAY_VERTEX] = points
	data[Mesh.ARRAY_TEX_UV] = uvs
	large.add_surface_from_arrays(Mesh.PRIMITIVE_POINTS, data)
	var copy := large.surface_get_arrays(0)
	check(copy[Mesh.ARRAY_VERTEX] == points and copy[Mesh.ARRAY_TEX_UV] == uvs, "Large surface fallback")
	print("Surface readback ", digest.finish().hex_encode(), " passed ", not failed)
	quit(int(failed))
