extends SceneTree

const EXPECTED_COMMIT := "714c9e2c165db2dcb7e6ea57e62a04204d3cfbfa"
const EXPECTED_LABELS := ["decoded", "oracle-measured", "native", "fallback", "unknown"]
# Cache for the synthetic GlobalHeights fixture built by _terrain_bytes().
var _terrain_fixture := PackedByteArray()
# Watchdog counter: a runtime error inside a test function aborts it without
# quit(), which would hang a headless run forever; _process fails loudly.
var _watchdog_frames := 0

# Synthetic RBMDL fixtures (docs/decoding-reference.md sections 2.1/2.2/2.4);
# no original assets. The unit cube is outward CCW (positive signed volume);
# the flat quad sheet has zero volume.
const CUBE_POSITIONS := [
	[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
	[0.0, 0.0, 1.0], [1.0, 0.0, 1.0], [1.0, 1.0, 1.0], [0.0, 1.0, 1.0],
]
const CUBE_OUTWARD := [
	0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
	1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
]
const QUAD_POSITIONS := [
	[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
]
const QUAD_INDICES := [0, 1, 2, 0, 2, 3]
# FacadeBump COLOR0/1/2 words (D3DCOLOR B,G,R,A): Z/normal, X/tangent and
# Y/bitangent bases, decoded (2c/255-1). With e = 2*128/255-1 the decoded
# frame is (e,e,1), (1,e,e), (e,1,e): clearly right-handed, so the tangent
# hand sign is +1.
const BUMP_BASIS_WORDS := [
	[255, 128, 128, 0],
	[128, 128, 255, 0],
	[128, 255, 128, 0],
]


func _fail(message: String) -> void:
	push_error("JC_EXTENSION_SMOKE_FAIL: " + message)
	quit(1)


func _check(condition: bool, message: String) -> bool:
	if not condition:
		_fail(message)
		return false
	return true


func _process(_delta: float) -> bool:
	# The tests run synchronously in _initialize and end with quit(); reaching
	# this many frames means a test aborted early (e.g. a runtime type error),
	# so fail instead of hanging the headless run. Returning false keeps the
	# tree running; the watchdog exits through _fail's quit(1).
	_watchdog_frames += 1
	if _watchdog_frames > 300:
		_fail("smoke watchdog: tests did not finish within 300 frames")
	return false


# --- little-endian fixture writers -------------------------------------------

func _f32_bits(value: float) -> int:
	match value:
		0.0:
			return 0x00000000
		1.0:
			return 0x3F800000
		-1.0:
			return 0xBF800000
		0.25:
			return 0x3E800000
		0.5:
			return 0x3F000000
		0.75:
			return 0x3F400000
	_fail("fixture float not in the bit table: %f" % value)
	return 0


func _put_u8(bytes: PackedByteArray, value: int) -> void:
	bytes.push_back(value & 0xFF)


func _put_u16(bytes: PackedByteArray, value: int) -> void:
	_put_u8(bytes, value)
	_put_u8(bytes, (value >> 8) & 0xFF)


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	for shift in range(0, 32, 8):
		_put_u8(bytes, (value >> shift) & 0xFF)


func _put_f32(bytes: PackedByteArray, value: float) -> void:
	_put_u32(bytes, _f32_bits(value))


func _put_str(bytes: PackedByteArray, text: String) -> void:
	_put_u32(bytes, text.length())
	bytes.append_array(text.to_utf8_buffer())


func _put_header(bytes: PackedByteArray, material_count: int) -> void:
	_put_u32(bytes, 5)  # format version
	bytes.append_array("RBMDL".to_utf8_buffer())
	_put_u32(bytes, 1)  # lod
	_put_u32(bytes, 3)  # flags
	_put_u32(bytes, 1)  # unknown_11
	for axis in range(3):
		_put_f32(bytes, -1.0)  # bounds min
	for axis in range(3):
		_put_f32(bytes, 1.0)  # bounds max
	_put_u32(bytes, material_count)


func _put_material_prefix(bytes: PackedByteArray, material_name: String) -> void:
	_put_str(bytes, material_name)
	_put_str(bytes, "a.dds")
	_put_str(bytes, "")
	_put_str(bytes, "")
	_put_str(bytes, "")
	for i in range(12):
		_put_f32(bytes, 1.0)
	for i in range(4):
		_put_f32(bytes, 0.0)
	_put_f32(bytes, 1.0)  # opacity


# GenericInterleaved24 cube: pos@0, encoded normal@12, uv@16, tail, indices.
func _put_cube_block(bytes: PackedByteArray, reversed_winding: bool) -> void:
	_put_u32(bytes, 3)  # primitive: triangle list
	_put_u32(bytes, 8)  # vertex count
	for position in CUBE_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
		bytes.append_array(PackedByteArray([255, 128, 0, 0]))  # encoded normal B,G,R,A
		_put_f32(bytes, 0.0)  # uv
		_put_f32(bytes, 0.0)
	_put_u32(bytes, 0xDEADBEEF)  # material tail
	_put_u32(bytes, 36)  # index count
	for i in range(0, 36, 3):
		var a: int = CUBE_OUTWARD[i]
		var b: int = CUBE_OUTWARD[i + 1]
		var c: int = CUBE_OUTWARD[i + 2]
		if reversed_winding:
			_put_u16(bytes, a)
			_put_u16(bytes, c)
			_put_u16(bytes, b)
		else:
			_put_u16(bytes, a)
			_put_u16(bytes, b)
			_put_u16(bytes, c)
	_put_u32(bytes, 0x89ABCDEF)  # sentinel


# EmissiveAlpha20 open sheet: flat quad, zero signed volume.
func _put_open_sheet_block(bytes: PackedByteArray) -> void:
	_put_u32(bytes, 3)
	_put_u32(bytes, 4)
	for position in QUAD_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
		_put_f32(bytes, 0.0)  # uv (EmissiveAlpha: pos@0, uv@12)
		_put_f32(bytes, 0.0)
	_put_u32(bytes, 0xDEADBEEF)
	_put_u32(bytes, 6)
	for index in QUAD_INDICES:
		_put_u16(bytes, index)
	_put_u32(bytes, 0x89ABCDEF)


# Skinned bind pose: SoA positions, 28-byte attribute records, bone stream
# with the single global bone 11 (weight 255 in slot 2 of every vertex).
func _put_skinned_block(bytes: PackedByteArray) -> void:
	_put_u32(bytes, 3)
	_put_u32(bytes, 4)
	for position in QUAD_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
	_put_u32(bytes, 4)  # repeated count
	for i in range(4):
		bytes.append_array(PackedByteArray([255, 127, 127, 128]))  # encoded normal
		bytes.append_array(PackedByteArray([127, 127, 255, 128]))  # tangent
		bytes.append_array(PackedByteArray([127, 255, 127, 128]))  # bitangent
		_put_f32(bytes, 0.25 * i)  # uv0@12
		_put_f32(bytes, 0.5)
		_put_f32(bytes, 0.25 * i)  # uv1@20
		_put_f32(bytes, 0.5)
	_put_u32(bytes, 4)  # bone stream repeated count
	for i in range(4):
		_put_u8(bytes, 0)
		_put_u8(bytes, 0)
		_put_u8(bytes, 255)  # slot 2 carries the whole weight
		_put_u8(bytes, 0)
		for slot in range(4):
			_put_u8(bytes, 0)  # palette index
	_put_u32(bytes, 1)  # palette flag
	_put_u32(bytes, 4)  # palette count
	_put_u32(bytes, 0)
	_put_u32(bytes, 11)  # palette entry 0: global bone 11
	for entry in range(17):
		_put_u32(bytes, 0xFFFFFFFF)
	_put_u32(bytes, 6)
	for index in QUAD_INDICES:
		_put_u16(bytes, index)
	_put_u32(bytes, 0x89ABCDEF)


# FacadeBump cube: 32-byte records (pos@0, COLOR0/1/2@12/16/20, uv@24),
# outward CCW indices.
func _put_bump_cube_block(bytes: PackedByteArray) -> void:
	_put_u32(bytes, 3)
	_put_u32(bytes, 8)
	for position in CUBE_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
		for word in BUMP_BASIS_WORDS:
			bytes.append_array(PackedByteArray(word))
		_put_f32(bytes, 0.0)  # uv@24
		_put_f32(bytes, 0.0)
	_put_u32(bytes, 0xDEADBEEF)
	_put_u32(bytes, 36)
	for i in range(0, 36, 3):
		_put_u16(bytes, CUBE_OUTWARD[i])
		_put_u16(bytes, CUBE_OUTWARD[i + 1])
		_put_u16(bytes, CUBE_OUTWARD[i + 2])
	_put_u32(bytes, 0x89ABCDEF)


func _cube_bytes(reversed_winding: bool) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "Diffuse")
	_put_cube_block(bytes, reversed_winding)
	return bytes


func _open_sheet_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "EmissiveAlpha")
	_put_open_sheet_block(bytes)
	return bytes


func _skinned_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "ShirtSkinnedBump")
	_put_skinned_block(bytes)
	return bytes


func _bump_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "FacadeBump")
	_put_bump_cube_block(bytes)
	return bytes


# --- test sections -------------------------------------------------------------

func _test_probe() -> bool:
	var probe := JCProbe.new()
	if probe == null:
		_fail("JCProbe.new() returned null")
		return false
	var info: Dictionary = probe.get_build_info()
	if not _check(str(info.get("name", "")) == "just_godot", "unexpected name: %s" % [info]):
		return false
	if not _check(str(info.get("version", "")) != "", "empty version"):
		return false
	if not _check(str(info.get("cxx_standard", "")) == "C++20",
			"unexpected C++ standard: %s" % [info.get("cxx_standard", "")]):
		return false
	if not _check(str(info.get("godot_cpp_commit", "")) == EXPECTED_COMMIT,
			"unexpected godot-cpp commit: %s" % [info.get("godot_cpp_commit", "")]):
		return false
	if not _check(str(info.get("build_type", "")) != "", "empty build type"):
		return false
	var labels: Array = info.get("provenance_labels", [])
	if not _check(labels == EXPECTED_LABELS, "unexpected provenance labels: %s" % [labels]):
		return false
	return true


func _test_valid_cube() -> bool:
	var result: Dictionary = JCMeshBridge.build_from_rbm_bytes(_cube_bytes(false))
	if not _check(result.get("mesh") != null, "cube: mesh is null: %s" % [result.get("error", {})]):
		return false
	if not _check(int(result.get("surface_count", -1)) == 1, "cube: surface_count"):
		return false
	if not _check(str(result.get("disposition", "")) == "ok",
			"cube: disposition %s" % [result.get("disposition")]):
		return false
	if not _check(bool(result.get("skinned", true)) == false, "cube: skinned flag"):
		return false
	if not _check(str(result.get("provenance", "")) == "decoded", "cube: provenance"):
		return false
	if not _check((result.get("error") as Dictionary).is_empty(), "cube: error not empty"):
		return false

	var mesh: ArrayMesh = result["mesh"]
	if not _check(mesh.get_surface_count() == 1, "cube: mesh surface count"):
		return false
	if not _check(mesh.surface_get_array_len(0) == 8, "cube: vertex count"):
		return false
	if not _check(mesh.surface_get_array_index_len(0) == 36, "cube: index count"):
		return false

	# Indices preserved (outward CCW, positive signed volume).
	var arrays: Array = mesh.surface_get_arrays(0)
	var indices: PackedInt32Array = arrays[Mesh.ARRAY_INDEX]
	if not _check(indices.size() == 36, "cube: index array size %d" % [indices.size()]):
		return false
	if not _check(indices[0] == 0 and indices[1] == 3 and indices[2] == 2,
			"cube: indices not preserved: %s" % [indices.slice(0, 6)]):
		return false

	# Source-local Y-up positions preserved verbatim (no axis/unit conversion).
	var positions: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
	if not _check(positions.size() == 8, "cube: position array size"):
		return false
	if not _check(positions[6] == Vector3(1.0, 1.0, 1.0),
			"cube: position not preserved: %s" % [positions[6]]):
		return false

	# Decoded normals: D3DCOLOR memory (255,128,0) -> (-1, 2*128/255-1, 1).
	# Godot stores surface normals as unit octahedron directions, so the
	# readback is the normalized normal within 16-bit quantization error.
	var normals: PackedVector3Array = arrays[Mesh.ARRAY_NORMAL]
	if not _check(normals.size() == 8, "cube: normal array size"):
		return false
	var expected_normal := Vector3(-1.0, 2.0 * 128.0 / 255.0 - 1.0, 1.0).normalized()
	if not _check(abs(normals[0].x - expected_normal.x) < 1e-4
			and abs(normals[0].y - expected_normal.y) < 1e-4
			and abs(normals[0].z - expected_normal.z) < 1e-4,
			"cube: normal not decoded: %s" % [normals[0]]):
		return false

	# Material descriptor: preserved slots, constants, native provenance.
	var materials: Array = result.get("materials", [])
	if not _check(materials.size() == 1, "cube: descriptor count"):
		return false
	var descriptor: Dictionary = materials[0]
	if not _check(str(descriptor.get("name", "")) == "Diffuse", "cube: descriptor name"):
		return false
	if not _check(str(descriptor.get("family", "")) == "generic-interleaved-24",
			"cube: descriptor family %s" % [descriptor.get("family")]):
		return false
	var textures: Array = descriptor.get("textures", [])
	if not _check(textures.size() == 4 and str(textures[0]) == "a.dds"
			and str(textures[1]) == "",
			"cube: texture slots not preserved: %s" % [textures]):
		return false
	var constants: Array = descriptor.get("constants", [])
	if not _check(constants.size() == 16, "cube: constants size"):
		return false
	if not _check(float(constants[0]) == 1.0 and float(constants[12]) == 0.0,
			"cube: constants values"):
		return false
	if not _check(is_equal_approx(float(descriptor.get("opacity", 0.0)), 1.0),
			"cube: opacity"):
		return false
	if not _check(int(descriptor.get("primitive", 0)) == 3, "cube: primitive"):
		return false
	if not _check(str(descriptor.get("provenance", "")) == "native",
			"cube: descriptor provenance"):
		return false
	if not _check(bool(descriptor.get("built", false)), "cube: built flag"):
		return false
	if not _check(str(descriptor.get("winding", "")) == "preserved",
			"cube: winding %s" % [descriptor.get("winding")]):
		return false
	if not _check(int(descriptor.get("surface_index", -2)) == 0, "cube: surface_index"):
		return false
	if not _check(descriptor.get("material") is StandardMaterial3D, "cube: descriptor material"):
		return false
	if not _check(mesh.surface_get_material(0) is StandardMaterial3D,
			"cube: mesh surface material"):
		return false
	return true


func _test_reversed_cube() -> bool:
	var result: Dictionary = JCMeshBridge.build_from_rbm_bytes(_cube_bytes(true))
	if not _check(result.get("mesh") != null, "reversed cube: mesh is null"):
		return false
	var mesh: ArrayMesh = result["mesh"]
	var indices: PackedInt32Array = mesh.surface_get_arrays(0)[Mesh.ARRAY_INDEX]
	if not _check(indices.size() == 36, "reversed cube: index size %d" % [indices.size()]):
		return false
	# The inward-wound source is normalized per triangle to the outward list.
	var mismatch := false
	for i in range(36):
		if indices[i] != CUBE_OUTWARD[i]:
			mismatch = true
			break
	if not _check(not mismatch, "reversed cube: winding not normalized: %s" % [indices.slice(0, 9)]):
		return false
	var descriptor: Dictionary = result["materials"][0]
	if not _check(str(descriptor.get("winding", "")) == "reversed",
			"reversed cube: winding %s" % [descriptor.get("winding")]):
		return false
	if not _check(str(result.get("disposition", "")) == "ok", "reversed cube: disposition"):
		return false
	return true


func _test_open_sheet() -> bool:
	var result: Dictionary = JCMeshBridge.build_from_rbm_bytes(_open_sheet_bytes())
	if not _check(result.get("mesh") == null, "open sheet: expected null mesh"):
		return false
	if not _check(int(result.get("surface_count", -1)) == 0, "open sheet: surface_count"):
		return false
	if not _check(str(result.get("disposition", "")) == "skipped",
			"open sheet: disposition %s" % [result.get("disposition")]):
		return false
	if not _check(str(result.get("provenance", "")) == "decoded", "open sheet: provenance"):
		return false
	var materials: Array = result.get("materials", [])
	if not _check(materials.size() == 1, "open sheet: descriptor count"):
		return false
	var descriptor: Dictionary = materials[0]
	if not _check(bool(descriptor.get("built", true)) == false, "open sheet: built flag"):
		return false
	if not _check(str(descriptor.get("winding", "")) == "skipped", "open sheet: winding"):
		return false
	if not _check(str(descriptor.get("skip_reason", "")) != "", "open sheet: skip_reason empty"):
		return false
	if not _check(int(descriptor.get("surface_index", 0)) == -1, "open sheet: surface_index"):
		return false
	if not _check(descriptor.get("material") == null, "open sheet: material not null"):
		return false
	return true


func _test_skinned() -> bool:
	# Without the opt-in gate the parse fails cleanly (unsupported).
	var gated: Dictionary = JCMeshBridge.build_from_rbm_bytes(_skinned_bytes(), false)
	if not _check(gated.get("mesh") == null, "skinned gated: expected null mesh"):
		return false
	if not _check(str(gated.get("disposition", "")) == "error", "skinned gated: disposition"):
		return false
	var gated_error: Dictionary = gated.get("error", {})
	if not _check(not gated_error.is_empty()
			and str(gated_error.get("code", "")) == "unsupported",
			"skinned gated: error code %s" % [gated_error.get("code")]):
		return false

	var result: Dictionary = JCMeshBridge.build_from_rbm_bytes(_skinned_bytes(), true)
	if not _check(result.get("mesh") != null, "skinned: mesh is null: %s" % [result.get("error", {})]):
		return false
	if not _check(bool(result.get("skinned", false)), "skinned: skinned flag"):
		return false
	var mesh: ArrayMesh = result["mesh"]
	if not _check(mesh.get_surface_count() == 1, "skinned: surface count"):
		return false
	if not _check(mesh.surface_get_array_len(0) == 4, "skinned: vertex count"):
		return false
	var descriptor: Dictionary = result["materials"][0]
	if not _check(bool(descriptor.get("skinned", false)), "skinned: descriptor skinned"):
		return false
	# Flat quad: zero volume, but skinned materials pass through untouched.
	if not _check(str(descriptor.get("winding", "")) == "preserved",
			"skinned: winding %s" % [descriptor.get("winding")]):
		return false

	# Skin arrays: global bone 11 in slot 2, normalized weight 1.0.
	var arrays: Array = mesh.surface_get_arrays(0)
	var bones: PackedInt32Array = arrays[Mesh.ARRAY_BONES]
	if not _check(bones.size() == 16, "skinned: bones size %d" % [bones.size()]):
		return false
	if not _check(bones[0] == 0 and bones[1] == 0 and bones[2] == 11 and bones[3] == 0,
			"skinned: bones %s" % [bones.slice(0, 8)]):
		return false
	var weights: PackedFloat32Array = arrays[Mesh.ARRAY_WEIGHTS]
	if not _check(weights.size() == 16, "skinned: weights size"):
		return false
	if not _check(weights[0] == 0.0 and weights[1] == 0.0
			and is_equal_approx(weights[2], 1.0) and weights[3] == 0.0,
			"skinned: weights %s" % [weights.slice(0, 8)]):
		return false

	# Decoded bind-pose normal: D3DCOLOR (255,127,127) -> (2c/255-1, 2c/255-1, 1),
	# stored by Godot as a unit octahedron direction (16-bit quantization).
	var normals: PackedVector3Array = arrays[Mesh.ARRAY_NORMAL]
	if not _check(normals.size() == 4, "skinned: normals size"):
		return false
	var expected_normal := Vector3(2.0 * 127.0 / 255.0 - 1.0, 2.0 * 127.0 / 255.0 - 1.0,
			1.0).normalized()
	if not _check(abs(normals[0].x - expected_normal.x) < 1e-4
			and abs(normals[0].y - expected_normal.y) < 1e-4
			and abs(normals[0].z - expected_normal.z) < 1e-4,
			"skinned: normals %s" % [normals[0]]):
		return false
	var uvs: PackedVector2Array = arrays[Mesh.ARRAY_TEX_UV]
	if not _check(uvs.size() == 4 and uvs[2] == Vector2(0.5, 0.5), "skinned: uvs %s" % [uvs]):
		return false
	return true


func _test_bump_family() -> bool:
	var result: Dictionary = JCMeshBridge.build_from_rbm_bytes(_bump_bytes())
	if not _check(result.get("mesh") != null, "bump: mesh is null: %s" % [result.get("error", {})]):
		return false
	var descriptor: Dictionary = result["materials"][0]
	if not _check(str(descriptor.get("family", "")) == "bump-basis-32",
			"bump: family %s" % [descriptor.get("family")]):
		return false
	if not _check(str(descriptor.get("winding", "")) == "preserved",
			"bump: winding %s" % [descriptor.get("winding")]):
		return false
	var mesh: ArrayMesh = result["mesh"]
	if not _check(mesh.get_surface_count() == 1, "bump: surface count"):
		return false
	var arrays: Array = mesh.surface_get_arrays(0)

	# Normals come from the decoded COLOR0 basis (no separate normal stream):
	# (255,128,128) -> (e, e, 1) with e = 2*128/255-1, stored as a unit
	# direction.
	var normals: PackedVector3Array = arrays[Mesh.ARRAY_NORMAL]
	if not _check(normals.size() == 8, "bump: normals size"):
		return false
	var expected_normal := Vector3(2.0 * 128.0 / 255.0 - 1.0, 2.0 * 128.0 / 255.0 - 1.0,
			1.0).normalized()
	if not _check(abs(normals[0].x - expected_normal.x) < 1e-4
			and abs(normals[0].y - expected_normal.y) < 1e-4
			and abs(normals[0].z - expected_normal.z) < 1e-4,
			"bump: normals %s" % [normals[0]]):
		return false

	# Tangents exist only for this family: COLOR1 (X basis) with the frame
	# handedness; the fixture frame is right-handed, so w is +1. Godot stores
	# tangents as unit octahedron directions with 16-bit quantization.
	var tangents: PackedFloat32Array = arrays[Mesh.ARRAY_TANGENT]
	if not _check(tangents.size() == 32, "bump: tangents size %d" % [tangents.size()]):
		return false
	var expected_tangent := Vector3(1.0, 2.0 * 128.0 / 255.0 - 1.0, 2.0 * 128.0 / 255.0 - 1.0).normalized()
	if not _check(abs(tangents[0] - expected_tangent.x) < 1e-3
			and abs(tangents[1] - expected_tangent.y) < 1e-3
			and abs(tangents[2] - expected_tangent.z) < 1e-3
			and tangents[3] > 0.0,
			"bump: tangents %s" % [tangents.slice(0, 4)]):
		return false
	return true


func _test_invalid_input() -> bool:
	var empty: Dictionary = JCMeshBridge.build_from_rbm_bytes(PackedByteArray())
	if not _check(empty.get("mesh") == null, "empty: expected null mesh"):
		return false
	if not _check(str(empty.get("disposition", "")) == "error", "empty: disposition"):
		return false
	var empty_error: Dictionary = empty.get("error", {})
	if not _check(not empty_error.is_empty()
			and str(empty_error.get("reason", "")) != "",
			"empty: error reason missing"):
		return false
	if not _check(str(empty_error.get("code", "")) == "malformed",
			"empty: error code %s" % [empty_error.get("code")]):
		return false

	var garbage: Dictionary = JCMeshBridge.build_from_rbm_bytes(
		("garbage".repeat(10)).to_utf8_buffer())
	if not _check(garbage.get("mesh") == null, "garbage: expected null mesh"):
		return false
	if not _check(str(garbage.get("disposition", "")) == "error", "garbage: disposition"):
		return false
	var garbage_error: Dictionary = garbage.get("error", {})
	if not _check(not garbage_error.is_empty()
			and str(garbage_error.get("formatted", "")) != "",
			"garbage: error missing"):
		return false
	return true


# --- terrain patch fixture (synthetic) ---------------------------------------
# 512x512 u16 LE grid with sample(x,z) = (x*3 + z*5) & 0xffff (docs section
# 5.1); no original assets. _terrain_fixture caches the built grid because
# the build is the slow part.
func _terrain_bytes() -> PackedByteArray:
	if not _terrain_fixture.is_empty():
		return _terrain_fixture
	var bytes := PackedByteArray()
	bytes.resize(524288)
	for z in 512:
		for x in 512:
			var sample := (x * 3 + z * 5) & 0xffff
			bytes[x * 2 + z * 1024] = sample & 0xff
			bytes[x * 2 + z * 1024 + 1] = (sample >> 8) & 0xff
	_terrain_fixture = bytes
	return bytes


func _test_terrain_patch() -> bool:
	var result: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), -16384.0, -16384.0, 3, "drawn")
	if not _check(str(result.get("disposition", "")) == "ok",
			"terrain: disposition %s" % [result.get("disposition")]):
		return false
	var error: Dictionary = result.get("error", {})
	if not _check(error.is_empty(), "terrain: error dict not empty"):
		return false
	var mesh: Variant = result.get("mesh")
	if not _check(mesh != null and mesh is ArrayMesh, "terrain: expected ArrayMesh"):
		return false
	if not _check(mesh.get_surface_count() == 1, "terrain: expected one surface"):
		return false
	var plan: Dictionary = result.get("plan", {})
	if not _check(int(plan.get("vertex_count", -1)) == 16, "terrain: vertex_count"):
		return false
	if not _check(int(plan.get("triangle_count", -1)) == 18, "terrain: triangle_count"):
		return false
	if not _check(int(plan.get("index_count", -1)) == 54, "terrain: index_count"):
		return false
	if not _check(int(plan.get("normal_count", -1)) == 16, "terrain: normal_count"):
		return false
	if not _check(str(plan.get("height_model", "")) == "drawn-u16", "terrain: height_model"):
		return false
	if not _check(str(plan.get("source_slot", "")) == "drawn", "terrain: source_slot"):
		return false
	if not _check(str(plan.get("diagonal", "")) == "bc", "terrain: diagonal"):
		return false
	if not _check(str(plan.get("grid_provenance", "")) == "decoded",
			"terrain: grid_provenance"):
		return false
	if not _check(str(plan.get("scale_provenance", "")) == "decoded",
			"terrain: scale_provenance"):
		return false
	if not _check(str(result.get("material_provenance", "")) == "native",
			"terrain: material_provenance"):
		return false
	# surface_get_arrays returns a positional Array (Mesh.ARRAY_* indexes),
	# not a Dictionary; the bridge fills vertex/normal/uv/index only.
	var arrays: Array = mesh.surface_get_arrays(0)
	var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
	var normals: PackedVector3Array = arrays[Mesh.ARRAY_NORMAL]
	var uvs: PackedVector2Array = arrays[Mesh.ARRAY_TEX_UV]
	var indices: PackedInt32Array = arrays[Mesh.ARRAY_INDEX]
	if not _check(vertices.size() == 16 and normals.size() == 16
			and uvs.size() == 16 and indices.size() == 54,
			"terrain: surface array sizes"):
		return false
	# First cell (patch width 4): triangles (0,1,4) and (1,5,4), sharing the
	# b-c diagonal — the same list jc_terrain_patch_indices emits.
	var first_cell: Array = []
	for i in 6:
		first_cell.append(indices[i])
	if not _check(first_cell == [0, 1, 4, 1, 5, 4],
			"terrain: first cell indices %s" % [first_cell]):
		return false
	# Vertex 0: world corner, sample(0,0) = 0 -> y 0. Y-up metres, no conversion.
	if not _check(vertices[0] == Vector3(-16384.0, 0.0, -16384.0),
			"terrain: vertex 0 %s" % [vertices[0]]):
		return false
	# Vertex 1: sample 3 -> drawn height 3*1785/65535 (kDrawnU16).
	var expected_y := 3.0 * 1785.0 / 65535.0
	if not _check(abs(vertices[1].y - expected_y) < 1e-4,
			"terrain: vertex 1 height %s" % [vertices[1].y]):
		return false
	# Chunk-relative UVs: vertex 0 at the origin, vertex 4 one 64 m cell along
	# +z (64/512 = 0.125 of the 512 m chunk).
	if not _check(uvs[0] == Vector2(0.0, 0.0), "terrain: uv 0"):
		return false
	if not _check(uvs[4] == Vector2(0.0, 0.125), "terrain: uv 4"):
		return false
	# Deterministic: the same input rebuilds identical triangles.
	var again: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), -16384.0, -16384.0, 3, "drawn")
	if not _check(str(again.get("disposition", "")) == "ok", "terrain: rebuild disposition"):
		return false
	var again_arrays: Array = again.get("mesh").surface_get_arrays(0)
	var again_indices: PackedInt32Array = again_arrays[Mesh.ARRAY_INDEX]
	if not _check(again_indices == indices, "terrain: rebuild not deterministic"):
		return false
	return true


func _test_terrain_invalid() -> bool:
	# Invalid bytes: null mesh + structured error, never a crash.
	var empty: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		PackedByteArray(), -16384.0, -16384.0, 3)
	if not _check(empty.get("mesh") == null, "terrain empty: expected null mesh"):
		return false
	if not _check(str(empty.get("disposition", "")) == "error", "terrain empty: disposition"):
		return false
	var empty_error: Dictionary = empty.get("error", {})
	if not _check(str(empty_error.get("code", "")) == "malformed"
			and str(empty_error.get("reason", "")) != "",
			"terrain empty: error %s" % [empty_error]):
		return false
	# Unknown source slot.
	var bad_slot: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), -16384.0, -16384.0, 3, "nope")
	if not _check(bad_slot.get("mesh") == null
			and str(bad_slot.get("disposition", "")) == "error"
			and str(bad_slot.get("error", {}).get("code", "")) == "invalid_argument",
			"terrain bad_slot: null mesh + invalid_argument"):
		return false
	# Non-finite origin rejects (jc_terrain_cache_cell behaviour).
	var nan_origin: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), INF, -16384.0, 3)
	if not _check(nan_origin.get("mesh") == null
			and str(nan_origin.get("disposition", "")) == "error",
			"terrain nan: null mesh + error"):
		return false
	# Off-grid origin rejects: no snapping, no wrap.
	var off_grid: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), -16384.0 + 32.0, -16384.0, 3)
	if not _check(off_grid.get("mesh") == null
			and str(off_grid.get("error", {}).get("code", "")) == "invalid_argument",
			"terrain off_grid: null mesh + invalid_argument"):
		return false
	# Out-of-island origin rejects at the node span (never the guest &511 wrap).
	var past_edge: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), 16384.0, -16384.0, 3)
	if not _check(past_edge.get("mesh") == null
			and str(past_edge.get("error", {}).get("code", "")) == "out_of_range",
			"terrain past_edge: null mesh + out_of_range"):
		return false
	# Zero size rejects: a patch spans at least one cell.
	var zero_size: Dictionary = JCTerrainBridge.build_patch_from_heightfield_bytes(
		_terrain_bytes(), -16384.0, -16384.0, 0)
	if not _check(zero_size.get("mesh") == null
			and str(zero_size.get("error", {}).get("code", "")) == "invalid_argument",
			"terrain zero_size: null mesh + invalid_argument"):
		return false
	return true


# --- world assembler fixtures (synthetic .blo/.lod/.rbm; docs 2.3/2.5) -------

# Encodes a finite dyadic float as IEEE 754 single-precision bits. The world
# fixture transforms use exactly representable values (small integers and
# halves); the repeated halving/doubling is exact in float64, so the encoded
# bits are exact too. Subnormals and non-dyadic values are not supported.
func _f32_bits_any(value: float) -> int:
	var sign := 0
	if value < 0.0:
		sign = 1
		value = -value
	if value == 0.0:
		return sign << 31
	var exponent := 0
	while value >= 2.0:
		value *= 0.5
		exponent += 1
	while value < 1.0:
		value *= 2.0
		exponent -= 1
	var biased := exponent + 127
	if biased >= 255:
		return (sign << 31) | 0x7F800000  # infinity
	var mantissa := int(round((value - 1.0) * 8388608.0))
	if mantissa == 8388608:
		mantissa = 0
		biased += 1
	return (sign << 31) | (biased << 23) | mantissa


func _put_f32_any(bytes: PackedByteArray, value: float) -> void:
	_put_u32(bytes, _f32_bits_any(value))


func _put_marker_any(bytes: PackedByteArray) -> void:
	for b in [0xb1, 0xef, 0xca, 0x0a, 0x08]:
		_put_u8(bytes, b)


# Marker + 12 floats: row-major basis[9] then translation[3] (docs 2.5).
func _put_transform_any(bytes: PackedByteArray, basis: Array, translation: Array) -> void:
	_put_marker_any(bytes)
	for v in basis:
		_put_f32_any(bytes, v)
	for v in translation:
		_put_f32_any(bytes, v)


# String form 1: 03 <u16 len> <text>.
func _put_string_form1_any(bytes: PackedByteArray, text: String) -> void:
	_put_u8(bytes, 0x03)
	_put_u16(bytes, text.length())
	bytes.append_array(text.to_utf8_buffer())


# The instance-tree terminator: 01 03 00 04 00 "inst".
func _put_inst_terminator_any(bytes: PackedByteArray) -> void:
	_put_u8(bytes, 0x01)
	_put_u8(bytes, 0x03)
	_put_u8(bytes, 0x00)
	_put_u16(bytes, 4)
	bytes.append_array("inst".to_utf8_buffer())


# A top-level record; when written first, its first nine bytes double as the
# file header (tag + header_hash == instance_id), matching shipped files.
func _put_top_level_any(bytes: PackedByteArray, instance_id: int, flags: int,
		basis: Array, translation: Array, property: PackedByteArray) -> void:
	for b in [0x01, 0x04, 0x00, 0x01, 0x00]:
		_put_u8(bytes, b)
	_put_u32(bytes, instance_id)
	for b in [0x01, 0x05, 0x00]:
		_put_u8(bytes, b)
	_put_u16(bytes, flags)
	_put_transform_any(bytes, basis, translation)
	bytes.append_array(property)


# A nested record with the common prefix: node tag + flags + child tag +
# before-marker tag + transform + property.
func _put_nested_any(bytes: PackedByteArray, flags: int, child_tag: int,
		before_marker: Array, basis: Array, translation: Array,
		property: PackedByteArray) -> void:
	_put_u8(bytes, 0x01)
	_put_u8(bytes, 0x05)
	_put_u8(bytes, 0x00)
	_put_u16(bytes, flags)
	_put_u32(bytes, child_tag)
	for b in before_marker:
		_put_u8(bytes, b)
	_put_transform_any(bytes, basis, translation)
	bytes.append_array(property)


# One synthetic .blo scene: two placeable top-level records (one with a
# negative-determinant basis and a lod that falls past a missing level), one
# empty lod, one record without a lod reference, one nested record and one
# unclassified marker (docs 2.5).
func _world_blo_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	var identity := [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
	var property_a := PackedByteArray()
	_put_string_form1_any(property_a, "models\\crate_a.lod")
	_put_inst_terminator_any(property_a)
	_put_top_level_any(bytes, 0x11110001, 0x000c, identity, [10.0, 20.0, 30.0], property_a)
	var mirrored := [-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
	var property_flip := PackedByteArray()
	_put_string_form1_any(property_flip, "models\\flip.lod")
	_put_inst_terminator_any(property_flip)
	_put_top_level_any(bytes, 0x22220002, 0x0001, mirrored, [1.0, 2.0, 3.0], property_flip)
	var property_broken := PackedByteArray()
	_put_string_form1_any(property_broken, "models\\broken.lod")
	_put_inst_terminator_any(property_broken)
	_put_top_level_any(bytes, 0x33330003, 0x0000, identity, [0.0, 0.0, 0.0], property_broken)
	var property_bare := PackedByteArray()
	_put_inst_terminator_any(property_bare)
	_put_top_level_any(bytes, 0x44440004, 0x0000, identity, [0.0, 0.0, 0.0], property_bare)
	var common := [0x01, 0x01, 0x00, 0x00, 0x00]
	_put_nested_any(bytes, 0x0021, 0x05d434b9, common, identity, [5.0, 5.0, 5.0], property_a)
	# An unclassified transform marker: 16 opaque bytes then the marker.
	for i in 16:
		_put_u8(bytes, 0xa0 + i)
	_put_marker_any(bytes)
	for i in 12:
		_put_f32_any(bytes, 1.0 if i in [0, 4, 8] else 0.0)
	return bytes


func _world_lod_assets() -> Dictionary:
	var assets := {}
	assets["crate_a.lod"] = "models\\crate_a.rbm\n".to_utf8_buffer()
	# Level 0 names a mesh that is not supplied; level 1 is the placeable cube.
	assets["flip.lod"] = "models\\missing.rbm\nmodels\\flip.rbm\n".to_utf8_buffer()
	assets["broken.lod"] = PackedByteArray()
	return assets


func _world_rbm_assets() -> Dictionary:
	return {
		"crate_a.rbm": _cube_bytes(false),
		"flip.rbm": _cube_bytes(false),
	}


func _world_terrain_request() -> Dictionary:
	return {
		"bytes": _terrain_bytes(),
		"origin_x": -16384.0,
		"origin_z": -16384.0,
		"size": 3,
		"source_slot": "drawn",
	}


func _test_world_assembler() -> bool:
	var result: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), _world_terrain_request())
	if not _check(str(result.get("disposition", "")) == "ok",
			"world: disposition %s" % [result.get("disposition")]):
		return false
	var error: Dictionary = result.get("error", {})
	if not _check(error.is_empty(), "world: error dict not empty"):
		return false
	if not _check(str(result.get("provenance", "")) == "decoded", "world: provenance"):
		return false
	if not _check(str(result.get("material_provenance", "")) == "native",
			"world: material_provenance"):
		return false
	var world: Variant = result.get("root")
	if not _check(world != null and world is Node3D, "world: root Node3D"):
		return false
	if not _check(int(world.get_meta("scene_hash")) == int(result.get("plan", {}).get("scene_hash", -1)),
			"world: root scene_hash meta"):
		return false
	root.add_child(world)

	# Plan: 4 top-level + 1 nested record; the unclassified marker is only counted.
	var plan: Dictionary = result.get("plan", {})
	var counts := {
		"placed_count": 2, "skipped_count": 2,
		"nested_reported_count": 1, "unclassified_count": 1,
	}
	for key in counts:
		if not _check(int(plan.get(key, -1)) == counts[key], "world: plan %s %s" % [key, plan.get(key)]):
			return false
	var placements: Array = plan.get("placements", [])
	if not _check(placements.size() == 5, "world: placements size %d" % [placements.size()]):
		return false

	# Placement 0: placed via the first lod level.
	var first: Dictionary = placements[0]
	if not _check(bool(first.get("placed")) and str(first.get("disposition")) == "placed"
			and str(first.get("lod_reference")) == "models\\crate_a.lod"
			and str(first.get("rbm_reference")) == "models\\crate_a.rbm"
			and int(first.get("lod_level_index")) == 0
			and int(first.get("surface_count")) == 1
			and float(first.get("determinant")) == 1.0,
			"world: placement 0 %s" % [first]):
		return false
	if not _check(first.get("translation") == [10.0, 20.0, 30.0]
			and first.get("basis_columns") == [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
			"world: placement 0 transform"):
		return false

	# Placement 1: negative determinant preserved; first placeable level wins
	# (level 0 names a mesh that is not supplied).
	var second: Dictionary = placements[1]
	if not _check(bool(second.get("placed"))
			and int(second.get("lod_level_index")) == 1
			and str(second.get("rbm_reference")) == "models\\flip.rbm"
			and float(second.get("determinant")) == -1.0,
			"world: placement 1 %s" % [second]):
		return false
	if not _check(second.get("basis_columns") == [-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
			"world: placement 1 mirrored basis"):
		return false

	# Placements 2-4: skipped with reasons; the nested record is reported only.
	var third: Dictionary = placements[2]
	if not _check(not bool(third.get("placed"))
			and str(third.get("disposition")) == "skipped"
			and str(third.get("reason")) != "",
			"world: placement 2 skip %s" % [third]):
		return false
	var fourth: Dictionary = placements[3]
	if not _check(str(fourth.get("reason")).find("no .lod reference") >= 0,
			"world: placement 3 reason %s" % [fourth]):
		return false
	var fifth: Dictionary = placements[4]
	if not _check(str(fifth.get("disposition")) == "nested_reported"
			and not bool(fifth.get("placed")),
			"world: placement 4 nested %s" % [fifth]):
		return false

	# Scene graph: terrain, two instances, camera — in that child order.
	if not _check(world.get_child_count() == 4, "world: child count %d" % [world.get_child_count()]):
		return false
	if not _check(world.get_child(0).get_name() == "TerrainPatch", "world: child 0 terrain"):
		return false
	if not _check(world.get_child(3).get_name() == "Frame4230Camera", "world: child 3 camera"):
		return false
	var terrain_report: Dictionary = result.get("terrain", {})
	if not _check(str(terrain_report.get("disposition", "")) == "ok"
			and terrain_report.get("node") != null
			and str(terrain_report.get("material_provenance", "")) == "native",
			"world: terrain report %s" % [terrain_report.get("disposition")]):
		return false
	var terrain_mesh: Variant = world.get_child(0).mesh
	if not _check(terrain_mesh != null and terrain_mesh is ArrayMesh
			and terrain_mesh.get_surface_count() == 1, "world: terrain mesh"):
		return false

	# Instance A: transform basis/translation match the .blo record exactly.
	var instance_a: Variant = world.get_node("WorldInstance_%d" % 0x11110001)
	if not _check(instance_a != null and instance_a is MeshInstance3D, "world: instance A"):
		return false
	var transform_a: Transform3D = instance_a.transform
	if not _check(transform_a.origin == Vector3(10.0, 20.0, 30.0),
			"world: instance A origin %s" % [transform_a.origin]):
		return false
	var basis_a: Basis = transform_a.basis
	if not _check(basis_a * Vector3(1, 0, 0) == Vector3(1, 0, 0)
			and basis_a * Vector3(0, 1, 0) == Vector3(0, 1, 0)
			and basis_a * Vector3(0, 0, 1) == Vector3(0, 0, 1),
			"world: instance A basis"):
		return false
	var mesh_a: Variant = instance_a.mesh
	if not _check(mesh_a != null and mesh_a is ArrayMesh
			and mesh_a.get_surface_count() == 1
			and int(instance_a.get_meta("instance_id")) == 0x11110001
			and str(instance_a.get_meta("material_provenance")) == "native",
			"world: instance A mesh/meta"):
		return false

	# Instance flip: mirrored basis preserved (negative determinant, no flip).
	var instance_flip: Variant = world.get_node("WorldInstance_%d" % 0x22220002)
	if not _check(instance_flip != null and instance_flip is MeshInstance3D, "world: instance flip"):
		return false
	var transform_flip: Transform3D = instance_flip.transform
	if not _check(transform_flip.origin == Vector3(1.0, 2.0, 3.0),
			"world: instance flip origin %s" % [transform_flip.origin]):
		return false
	var basis_flip: Basis = transform_flip.basis
	var x_img: Vector3 = basis_flip * Vector3(1, 0, 0)
	var y_img: Vector3 = basis_flip * Vector3(0, 1, 0)
	var z_img: Vector3 = basis_flip * Vector3(0, 0, 1)
	if not _check(x_img == Vector3(-1, 0, 0) and y_img == Vector3(0, 1, 0)
			and z_img == Vector3(0, 0, 1),
			"world: instance flip basis %s" % [x_img, y_img, z_img]):
		return false
	if not _check(x_img.cross(y_img).dot(z_img) == -1.0, "world: instance flip determinant"):
		return false

	# Camera: the exact frame-4230 parameters of docs section 5.11.
	var camera: Variant = world.get_node("Frame4230Camera")
	if not _check(camera != null and camera is Camera3D, "world: camera node"):
		return false
	var camera_transform: Transform3D = camera.transform
	var eye := Vector3(14803.628, 123.680, -13790.794)
	if not _check(camera_transform.origin.distance_to(eye) < 0.01,
			"world: camera eye %s" % [camera_transform.origin]):
		return false
	if not _check(camera.get_fov() == 65.0, "world: camera fov %f" % [camera.get_fov()]):
		return false
	var forward := Vector3(-0.6531, -0.7567, -0.0295).normalized()
	var view := camera_transform.basis * Vector3(0, 0, -1)
	if not _check(view.distance_to(forward) < 1e-4, "world: camera view %s" % [view]):
		return false
	var cam_x: Vector3 = camera_transform.basis * Vector3(1, 0, 0)
	var cam_y: Vector3 = camera_transform.basis * Vector3(0, 1, 0)
	var cam_z: Vector3 = camera_transform.basis * Vector3(0, 0, 1)
	if not _check(abs(cam_x.dot(cam_x) - 1.0) < 1e-4
			and abs(cam_x.cross(cam_y).dot(cam_z) - 1.0) < 1e-4,
			"world: camera basis orthonormal"):
		return false
	if not _check(int(camera.get_meta("frame")) == 4230
			and float(camera.get_meta("fov_degrees")) == 65.0
			and float(camera.get_meta("pitch_degrees")) == -49.17
			and float(camera.get_meta("roll_degrees")) == -0.71
			and str(camera.get_meta("clip_depth")) == "vulkan_right_handed_0_1"
			and bool(camera.get_meta("y_flip"))
			and str(camera.get_meta("provenance")) == "decoded",
			"world: camera metadata"):
		return false
	var camera_report: Dictionary = result.get("camera", {})
	if not _check(int(camera_report.get("frame", -1)) == 4230
			and camera_report.get("eye") == [14803.628, 123.680, -13790.794]
			and camera_report.get("target") == [14607.6937, -103.3252, -13799.6454]
			and camera_report.get("forward") == [-0.6531, -0.7567, -0.0295],
			"world: camera report params"):
		return false

	# Determinism: the same input bytes rebuild the same scene structure.
	var again: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {})
	if not _check(str(again.get("disposition", "")) == "ok", "world: rebuild disposition"):
		return false
	if not _check(int(again.get("plan", {}).get("scene_hash", -1))
			== int(plan.get("scene_hash", -2)), "world: scene_hash determinism"):
		return false
	if not _check(str(again.get("terrain", {}).get("disposition", "")) == "absent"
			and again.get("terrain", {}).get("node") == null,
			"world: no terrain request -> absent"):
		return false
	var world_again: Variant = again.get("root")
	if not _check(world_again.get_child_count() == 3, "world: rebuild child count"):
		return false
	var instance_again: Variant = world_again.get_node("WorldInstance_%d" % 0x11110001)
	var transform_again: Transform3D = instance_again.transform
	if not _check(transform_again.origin == transform_a.origin, "world: rebuild origin"):
		return false
	var basis_again: Basis = transform_again.basis
	if not _check(basis_again * Vector3(1, 0, 0) == Vector3(1, 0, 0)
			and basis_again * Vector3(0, 1, 0) == Vector3(0, 1, 0)
			and basis_again * Vector3(0, 0, 1) == Vector3(0, 0, 1),
			"world: rebuild basis"):
		return false
	var indices_a: PackedInt32Array = mesh_a.surface_get_arrays(0)[Mesh.ARRAY_INDEX]
	var indices_again: PackedInt32Array = instance_again.mesh.surface_get_arrays(0)[Mesh.ARRAY_INDEX]
	if not _check(indices_again == indices_a, "world: rebuild mesh indices"):
		return false

	# A malformed .blo yields a structured error, never a crash.
	var broken: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		PackedByteArray(), {}, {}, {})
	if not _check(broken.get("root") == null
			and str(broken.get("disposition", "")) == "error"
			and str(broken.get("error", {}).get("code", "")) == "malformed",
			"world: broken blo %s" % [broken.get("error", {})]):
		return false
	# The rebuilt scene was never parented: free it explicitly (the first
	# scene belongs to the tree and is freed with the Window at quit).
	world_again.free()
	return true


func _initialize() -> void:
	if not _test_probe():
		return
	if not _test_valid_cube():
		return
	if not _test_reversed_cube():
		return
	if not _test_open_sheet():
		return
	if not _test_skinned():
		return
	if not _test_bump_family():
		return
	if not _test_invalid_input():
		return
	if not _test_terrain_patch():
		return
	if not _test_terrain_invalid():
		return
	if not _test_world_assembler():
		return
	var probe := JCProbe.new()
	var info: Dictionary = probe.get_build_info()
	print("JC_EXTENSION_SMOKE_OK name=%s version=%s build_type=%s" % [
		info.get("name", ""), info.get("version", ""), info.get("build_type", "")
	])
	quit(0)
