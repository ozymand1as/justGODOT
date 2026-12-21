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
		16.0:
			return 0x41800000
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


# W2.1: the same prefix with explicit texture slots (the FacadeBump normal
# fixture needs slot 3 filled; the shipped layout is slot0 diffuse, slot3
# normal — docs/decoding-reference.md section 5.7).
func _put_material_prefix_slots(bytes: PackedByteArray, material_name: String,
		slots: Array) -> void:
	_put_str(bytes, material_name)
	for slot in slots:
		_put_str(bytes, slot)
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
# with the single global bone `bone_index` (weight 255 in slot 2 of every
# vertex; default 11 keeps the JCMeshBridge fixture unchanged).
func _put_skinned_block(bytes: PackedByteArray, bone_index: int = 11) -> void:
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
	_put_u32(bytes, bone_index)  # palette entry 0: the global skeleton bone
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


# W3.1: the skinned RBM retargeted to the synthetic 3-bone SKL (the palette
# maps to global skeleton bone 2, "child_b", instead of the JCMeshBridge
# fixture's 11-bone target).
func _skinned_character_rbm_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "ShirtSkinnedBump")
	_put_skinned_block(bytes, 2)
	return bytes


func _bump_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "FacadeBump")
	_put_bump_cube_block(bytes)
	return bytes


# W2.1: FacadeBump with the normal slot filled (slot0 diffuse "a.dds",
# slot3 normal "d.dds"): the world texture path resolves both and the
# ShaderMaterial gets texture_diffuse + texture_normal.
func _bump_bytes_with_normal() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix_slots(bytes, "FacadeBump", ["a.dds", "", "", "d.dds"])
	_put_bump_cube_block(bytes)
	return bytes


# --- character bridge fixtures (SKL v1 / ANIM v2, docs sections 3.1/3.2) ------
# Synthetic bytes only; no original assets. Writes at absolute offsets so the
# fixed 140-byte SKL bone payload can be filled field by field.

func _put_u32_at(bytes: PackedByteArray, at: int, value: int) -> void:
	for shift in range(0, 32, 8):
		bytes[at + (shift / 8)] = (value >> shift) & 0xFF


func _put_i32_at(bytes: PackedByteArray, at: int, value: int) -> void:
	_put_u32_at(bytes, at, value)


func _put_f32_at(bytes: PackedByteArray, at: int, value: float) -> void:
	_put_u32_at(bytes, at, _f32_bits(value))


# A three-bone SKL v1 record: root_bone (parent -1), child_a (parent 0) and
# child_b (parent 1) with distinct bind translations. Bind translations use
# only floats already in the _f32_bits table. Inverse-bind payloads stay zero
# (the reader preserves them; Skeleton3D does not expose them).
func _character_skl_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("SKL".to_utf8_buffer())
	_put_u32(bytes, 1)  # version 1
	_put_u32(bytes, 3)  # bone count
	# Bone 0: root_bone, parent -1, bind (0, 0, 0).
	_put_str(bytes, "root_bone")
	var payload: int = bytes.size()
	bytes.resize(payload + 140)
	_put_i32_at(bytes, payload + 72, -1)
	# Bone 1: child_a, parent 0, bind (1.0, 0.5, 0.25).
	_put_str(bytes, "child_a")
	payload = bytes.size()
	bytes.resize(payload + 140)
	_put_f32_at(bytes, payload + 60, 1.0)
	_put_f32_at(bytes, payload + 64, 0.5)
	_put_f32_at(bytes, payload + 68, 0.25)
	_put_i32_at(bytes, payload + 72, 0)
	# Bone 2: child_b, parent 1, bind (-1.0, 0.75, 0.5).
	_put_str(bytes, "child_b")
	payload = bytes.size()
	bytes.resize(payload + 140)
	_put_f32_at(bytes, payload + 60, -1.0)
	_put_f32_at(bytes, payload + 64, 0.75)
	_put_f32_at(bytes, payload + 68, 0.5)
	_put_i32_at(bytes, payload + 72, 1)
	return bytes


# A two-track ANIM v2 record (duration 1.0 s): "child_a" with two rotation
# keys (t=0 identity; t=0.5 quaternion (0, 0.5, 0, 0.5)) and two translation
# keys (t=0 (1.0, 0.5, 0.25); t=1 (-1.0, 0.75, 0.5)), plus "child_b" with one
# identity rotation key. Key floats are hand-written IEEE-754 binary16 bits
# of exact values: 0x0000 = 0, 0x3000 = 0.25, 0x3800 = 0.5, 0x3A00 = 0.75,
# 0x3C00 = 1, 0xBC00 = -1.
func _character_anim_bytes() -> PackedByteArray:
	const H_ZERO := 0x0000
	const H_QUARTER := 0x3000
	const H_HALF := 0x3800
	const H_THREE_QUARTERS := 0x3A00
	const H_ONE := 0x3C00
	const H_NEG_ONE := 0xBC00
	var bytes := PackedByteArray()
	bytes.append_array("ANIM".to_utf8_buffer())
	_put_u32(bytes, 2)  # version 2
	_put_f32(bytes, 0.0)  # unknown_08 (preserved, unused)
	_put_f32(bytes, 1.0)  # duration, seconds
	_put_u32(bytes, 2)  # track count
	# Track "child_a": the name is stored twice and both copies must agree.
	_put_str(bytes, "child_a")
	_put_str(bytes, "child_a")
	_put_u32(bytes, 2)  # rotation key count
	# Key t=0: identity quaternion (0, 0, 0, 1).
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ONE)
	# Key t=0.5: quaternion (0, 1, 0, 0) — a normalized 180-degree yaw
	# (docs section 3.2: ANIM quaternions are normalized; Godot's rotation
	# tracks only apply unit-length keys, so the fixture ships one).
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u32(bytes, 2)  # translation key count
	_put_u16(bytes, 0)  # separator before the keys
	# Key t=0: translation (1.0, 0.5, 0.25).
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, H_QUARTER)
	_put_u16(bytes, H_ZERO)
	# Key t=1.0: translation (-1.0, 0.75, 0.5).
	_put_u16(bytes, H_NEG_ONE)
	_put_u16(bytes, H_THREE_QUARTERS)
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, 0)  # separator after the keys
	# Track "child_b": one identity rotation key, no translations.
	_put_str(bytes, "child_b")
	_put_str(bytes, "child_b")
	_put_u32(bytes, 1)  # rotation key count
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ONE)
	_put_u32(bytes, 0)  # translation key count
	_put_u16(bytes, 0)  # separator before the keys
	_put_u16(bytes, 0)  # separator after the keys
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
			"world: instance flip basis %s %s %s" % [x_img, y_img, z_img]):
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


# --- mission world assembly (W1.4/W1.6, synthetic) -----------------------------

# One synthetic .cgd: two transforms, one lod string ("models\crate_a.lod",
# resolvable to the cube), lod indices {0, 5} — the second index is out of
# range (counted, never placed). Layout per docs section 2.5.
func _mission_world_cgd_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u32(bytes, 0x83030314)  # magic
	_put_u32(bytes, 1)           # variant
	_put_u32(bytes, 2)           # transform_count
	_put_u32(bytes, 1)           # lod_count
	for i in range(0x44 - 0x10):
		_put_u8(bytes, i)        # opaque header filler
	for t in range(2):
		for f in range(16):
			var value := 0.0
			if f in [0, 5, 10]:
				value = 1.0      # identity basis (row-vector)
			if f == 12:
				value = 100.0 * t  # translation x
			_put_f32_any(bytes, value)
	_put_u16(bytes, 0)           # transform 0 -> lod string 0
	_put_u16(bytes, 5)            # transform 1 -> out of range
	bytes.append_array("models\\crate_a.lod".to_utf8_buffer())
	bytes.append(0)               # NUL terminator
	return bytes


func _test_mission_world_assembler() -> bool:
	# JCWorldAssembler.build_mission_world_scene (W1.4): the primary .blo
	# container + a sibling .cgd + the lod/rbm assets through the mission
	# assembly; plus the bridge's no-content error path and the
	# realize_pending_spawns skip path (the bridge allows no in-memory
	# resolver, so the node-building realize path is asserted structurally).
	# Synthetic fixtures only — no JC_GAME_ROOT, no corpus, no wall clock.
	if not _check(ClassDB.class_exists("JCWorldAssembler"),
			"mission world: assembler class not registered"):
		return false
	var containers: Array = [{"name": "st_sea_test.blo", "bytes": _world_blo_bytes()}]
	var cgd_assets: Array = [{"name": "st_sea_test.cgd", "bytes": _mission_world_cgd_bytes()}]
	var result: Dictionary = JCWorldAssembler.build_mission_world_scene(
		containers, cgd_assets, _world_lod_assets(), _world_rbm_assets(), {})
	if not _check(str(result.get("disposition", "")) == "ok",
			"mission world: disposition %s" % [result.get("disposition")]):
		return false
	var root: Variant = result.get("root")
	if not _check(root != null and root is Node3D, "mission world: root Node3D"):
		return false
	if not _check(int(root.get_meta("scene_hash")) == int(result.get("scene_hash", -1)),
			"mission world: root scene_hash meta"):
		return false

	# The .blo container plan: the beach fixture places 2 records (crate_a +
	# flip), skips 2, reports 1 nested.
	var plan: Dictionary = result.get("plan", {})
	var container_reports: Array = plan.get("containers", [])
	if not _check(container_reports.size() == 1, "mission world: container count"):
		return false
	var container: Dictionary = container_reports[0]
	if not _check(str(container.get("disposition", "")) == "ok",
			"mission world: container disposition"):
		return false
	var container_plan: Dictionary = container.get("plan", {})
	if not _check(int(container_plan.get("placed_count", -1)) == 2
			and int(container_plan.get("skipped_count", -1)) == 2
			and int(container_plan.get("nested_reported_count", -1)) == 1,
			"mission world: container plan counts %s" % [container_plan.get("placed_count")]):
		return false

	# The .cgd plan: transform 0 places through its lod string; transform 1's
	# lod index is out of range (counted, never placed).
	var cgd_reports: Array = plan.get("cgd", [])
	if not _check(cgd_reports.size() == 1, "mission world: cgd count"):
		return false
	var cgd_plan: Dictionary = cgd_reports[0]
	if not _check(str(cgd_plan.get("disposition", "")) == "ok", "mission world: cgd disposition"):
		return false
	if not _check(int(cgd_plan.get("placed_count", -1)) == 1
			and int(cgd_plan.get("skipped_count", -1)) == 1
			and int(cgd_plan.get("invalid_lod_index_count", -1)) == 1,
			"mission world: cgd plan counts %s" % [cgd_plan.get("placed_count")]):
		return false
	var cgd_placement: Dictionary = (cgd_plan.get("placements", []) as Array)[0]
	if not _check(bool(cgd_placement.get("placed", false))
			and str(cgd_placement.get("lod_reference", "")) == "models\\crate_a.lod"
			and str(cgd_placement.get("rbm_reference", "")) == "models\\crate_a.rbm"
			and int(cgd_placement.get("transform_index", -1)) == 0,
			"mission world: cgd placement %s" % [cgd_placement]):
		return false
	# The cgd transform: translation x = 0 for transform 0, identity basis.
	if not _check((cgd_placement.get("translation", []) as Array)[0] == 0.0,
			"mission world: cgd translation"):
		return false

	# Scene graph: 2 world instances + 1 cgd placement (no terrain request).
	if not _check(root.get_child_count() == 3,
			"mission world: child count %d" % [root.get_child_count()]):
		return false
	var cgd_node: Variant = root.get_child(2)
	if not _check(cgd_node != null and cgd_node is MeshInstance3D
			and str(cgd_node.get_name()).begins_with("CgdPlacement_")
			and str(cgd_node.get_meta("composition_provenance", "")) == "native",
			"mission world: cgd node %s" % [cgd_node]):
		return false
	var instance: Variant = root.get_child(0)
	if not _check(instance != null and instance is MeshInstance3D,
			"mission world: instance node"):
		return false
	if not _check(int(instance.get_meta("container_index", -1)) == 0,
			"mission world: instance container_index"):
		return false

	# Determinism: the same inputs rebuild the same combined scene hash.
	var again: Dictionary = JCWorldAssembler.build_mission_world_scene(
		containers, cgd_assets, _world_lod_assets(), _world_rbm_assets(), {})
	if not _check(str(again.get("disposition", "")) == "ok", "mission world: rebuild disposition"):
		return false
	if not _check(int(again.get("scene_hash", -1)) == int(result.get("scene_hash", -2)),
			"mission world: scene_hash determinism"):
		return false
	# W14.12: the source origin is the placed-instance union AABB centre (the
	# reference scene recentre rule, native derivation) and is deterministic.
	var scene_origin: Variant = result.get("scene_origin")
	if not _check(scene_origin is Vector3
			and (again.get("scene_origin") as Vector3).is_equal_approx(scene_origin as Vector3),
			"mission world: scene_origin %s" % [scene_origin]):
		return false

	# No parseable container: a structured error, never a crash.
	var broken: Dictionary = JCWorldAssembler.build_mission_world_scene(
		[{"name": "broken.blo", "bytes": PackedByteArray([0xFF, 0x00])}], [], {}, {}, {})
	if not _check(broken.get("root") == null
			and str(broken.get("disposition", "")) == "error"
			and not (broken.get("error", {}) as Dictionary).is_empty(),
			"mission world: no-container error %s" % [broken.get("error", {})]):
		return false
	# An empty container entry (not a Dictionary) is a per-container skip,
	# never a crash (with the one broken container above nothing parses).
	var skipped_entry: Dictionary = JCWorldAssembler.build_mission_world_scene(
		["not a dictionary"], [], {}, {}, {})
	if not _check(str(skipped_entry.get("disposition", "")) == "error",
			"mission world: bad entry skip %s" % [skipped_entry.get("disposition")]):
		return false

	# The bridge surface: build_mission_world without an installation is a
	# structured error (the content service is not open), never a crash.
	if not _check(ClassDB.class_exists("JCGameBridge"),
			"mission world: bridge class not registered"):
		return false
	var bridge := JCGameBridge.new()
	bridge.boot("")
	bridge.register_mission("smoke_world", _mission_bytes())
	bridge.menu_action("boot_complete")
	var started: Dictionary = bridge.start_mission("smoke_world")
	if not _check(str(started.get("disposition", "")) == "ok", "mission world: mission start"):
		return false
	var world: Dictionary = bridge.build_mission_world("smoke_world")
	if not _check(str(world.get("disposition", "")) == "error"
			and str((world.get("error", {}) as Dictionary).get("code", "")) == "invalid_argument",
			"mission world: no-content error path %s" % [world.get("error", {})]):
		return false
	# realize_pending_spawns without a spawn path (no resolver attached at
	# mission start): a labelled skip, never an error; idempotent shape.
	var spawns: Dictionary = bridge.realize_pending_spawns()
	if not _check(str(spawns.get("disposition", "")) == "skipped"
			and not str(spawns.get("reason", "")).is_empty()
			and int(spawns.get("report_total", -1)) == 0,
			"mission world: realize skip path %s" % [spawns]):
		return false
	var spawns_again: Dictionary = bridge.realize_pending_spawns()
	if not _check(str(spawns_again.get("disposition", "")) == "skipped",
			"mission world: realize skip is idempotent"):
		return false

	# Neither scene was parented (the mission world test never adds them to
	# the tree): free both explicitly.
	root.free()
	again.get("root").free()
	return true


# --- texture bridge fixtures (synthetic) --------------------------------------

# Synthetic uncompressed DDS: A8R8G8B8 (DDPF_RGB | DDPF_ALPHAPIXELS, 32 bpp,
# BGRA memory), single mip, 128-byte header span (docs 4.1). Stored texel
# (x, y) = (B = 16*x, G = 16*y, R = 128, A = 255); the decoder swizzles BGRA
# to RGBA, so a decoded pixel (x, y) = (128, 16*y, 16*x, 255).
func _dds_a8r8g8b8(width: int, height: int) -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("DDS ".to_ascii_buffer())
	_put_u32(bytes, 124)  # dwSize
	_put_u32(bytes, 0)    # dwFlags (no mipmap flag)
	_put_u32(bytes, height)
	_put_u32(bytes, width)
	_put_u32(bytes, 0)    # pitch
	_put_u32(bytes, 0)    # depth
	_put_u32(bytes, 0)    # mip count (unused without the flag)
	for i in 11:
		_put_u32(bytes, 0)  # reserved1
	_put_u32(bytes, 32)     # DDS_PIXELFORMAT dwSize
	_put_u32(bytes, 0x41)   # DDPF_RGB | DDPF_ALPHAPIXELS
	_put_u32(bytes, 0)      # fourCC
	_put_u32(bytes, 32)     # bit count
	_put_u32(bytes, 0x00ff0000)  # R mask
	_put_u32(bytes, 0x0000ff00)  # G mask
	_put_u32(bytes, 0x000000ff)  # B mask
	_put_u32(bytes, 0xff000000)  # A mask
	_put_u32(bytes, 0)      # caps
	_put_u32(bytes, 0)      # caps2
	_put_u32(bytes, 0)      # caps3
	_put_u32(bytes, 0)      # caps4
	_put_u32(bytes, 0)      # reserved2
	for y in height:
		for x in width:
			bytes.append_array(PackedByteArray([16 * x, 16 * y, 128, 255]))  # B,G,R,A
	return bytes


func _test_texture_bridge() -> bool:
	var dds := _dds_a8r8g8b8(4, 4)
	var result: Dictionary = JCTextureBridge.decode_image_bytes(dds)
	if not _check(str(result.get("disposition", "")) == "ok",
			"texture: disposition %s" % [result.get("disposition")]):
		return false
	var error: Dictionary = result.get("error", {})
	if not _check(error.is_empty(), "texture: error dict not empty"):
		return false
	if not _check(str(result.get("provenance", "")) == "decoded", "texture: provenance"):
		return false
	if not _check(int(result.get("width", -1)) == 4 and int(result.get("height", -1)) == 4,
			"texture: dimensions"):
		return false
	if not _check(int(result.get("mip_count", -1)) == 1 and int(result.get("face_count", -1)) == 1
			and not bool(result.get("cube", true)),
			"texture: mip/face/cube"):
		return false
	if not _check(str(result.get("format_name", "")) == "A8R8G8B8",
			"texture: format_name %s" % [result.get("format_name")]):
		return false
	var levels: Array = result.get("levels", [])
	if not _check(levels.size() == 1, "texture: levels size %d" % [levels.size()]):
		return false
	var level: PackedByteArray = levels[0]
	if not _check(level.size() == 64, "texture: level size %d" % [level.size()]):
		return false
	# Pixel (1, 2): stored BGRA (B = 16, G = 32, R = 128, A = 255) -> RGBA out.
	var at: int = (2 * 4 + 1) * 4
	if not _check(level[at] == 128 and level[at + 1] == 32 and level[at + 2] == 16
			and level[at + 3] == 255,
			"texture: pixel parity %s" % [level.slice(at, at + 4)]):
		return false
	# Malformed bytes: structured error, never a crash.
	var empty: Dictionary = JCTextureBridge.decode_image_bytes(PackedByteArray())
	if not _check(str(empty.get("disposition", "")) == "error"
			and str(empty.get("error", {}).get("code", "")) == "unsupported"
			and empty.get("levels", []).size() == 0,
			"texture: empty bytes %s" % [empty.get("error", {})]):
		return false
	var garbage: Dictionary = JCTextureBridge.decode_image_bytes("not an image".to_utf8_buffer())
	if not _check(str(garbage.get("disposition", "")) == "error"
			and str(garbage.get("error", {}).get("code", "")) == "unsupported",
			"texture: garbage bytes %s" % [garbage.get("error", {})]):
		return false
	# The source label is echoed in the error.
	var sourced: Dictionary = JCTextureBridge.decode_image_bytes(PackedByteArray(), "synth.dds")
	if not _check(str(sourced.get("error", {}).get("source", "")) == "synth.dds",
			"texture: source label %s" % [sourced.get("error", {})]):
		return false
	# The diagnostic missing-texture bytes: 8x8 magenta/black checker, parity
	# with godot/scripts/texture_material.gd missing_texture(): pixel (x, y) is
	# magenta when (x/4 + y/4) is even, black otherwise (docs 4.3).
	var missing_bytes: PackedByteArray = JCTextureBridge.missing_texture_rgba8()
	if not _check(missing_bytes.size() == 256,
			"texture: missing bytes size %d" % [missing_bytes.size()]):
		return false
	for y in 8:
		for x in 8:
			var checker_at: int = (y * 8 + x) * 4
			var magenta: bool = ((x / 4 + y / 4) % 2) == 0
			var expected_r: int = 255 if magenta else 0
			if not _check(missing_bytes[checker_at] == expected_r
					and missing_bytes[checker_at + 1] == 0
					and missing_bytes[checker_at + 2] == expected_r
					and missing_bytes[checker_at + 3] == 255,
					"texture: checker pixel (%d, %d)" % [x, y]):
				return false
	var missing_texture: Variant = JCTextureBridge.make_missing_texture()
	if not _check(missing_texture != null and missing_texture is ImageTexture
			and missing_texture.get_width() == 8 and missing_texture.get_height() == 8
			and str(missing_texture.get_meta("provenance")) == "fallback",
			"texture: missing texture resource"):
		return false
	# A decoded level becomes an ImageTexture with the expected dimensions.
	var level_texture: Variant = JCTextureBridge.texture_from_rgba8_level(level, 4, 4)
	if not _check(level_texture != null and level_texture is ImageTexture
			and level_texture.get_width() == 4 and level_texture.get_height() == 4,
			"texture: level texture"):
		return false
	# Invalid level input yields null, never a crash.
	if not _check(JCTextureBridge.texture_from_rgba8_level(level, 8, 8) == null,
			"texture: bad level size -> null"):
		return false
	return true


# --- HUD data/art (W9.1; synthetic, no installation) ---------------------------

func _test_hud_art() -> bool:
	var report: Dictionary = JCHudArt.plan_report()
	if not _check(int(report.get("element_count", 0)) == 20
			and (report.get("elements", []) as Array).size() == 20,
			"hud: element table"):
		return false
	if not _check(int(report.get("census", {}).get("art_refs", 0)) == 34
			and int(report.get("hash", 0)) != 0,
			"hud: art refs + hash"):
		return false
	var placeholder: Variant = JCHudArt.placeholder_texture(8, 8, Color(1, 0, 1, 1))
	if not _check(placeholder != null and placeholder is ImageTexture
			and placeholder.get_width() == 8 and placeholder.get_height() == 8
			and str(placeholder.get_meta("provenance")) == "fallback",
			"hud: placeholder texture"):
		return false
	var sub: Variant = JCHudArt.atlas_texture(placeholder, Rect2(0, 0, 4, 4))
	if not _check(sub != null and sub is AtlasTexture,
			"hud: atlas texture"):
		return false
	# Synthetic .abc metrics + atlas -> bitmap FontFile.
	var atlas_image := Image.create(64, 64, false, Image.FORMAT_RGBA8)
	atlas_image.fill(Color(1, 1, 1, 1))
	var atlas := ImageTexture.create_from_image(atlas_image)
	var metrics := PackedByteArray()
	_put_u32(metrics, 5)  # version
	_put_f32(metrics, 16.0)  # line height
	_put_f32(metrics, 0.0)
	_put_f32(metrics, 0.0)
	_put_f32(metrics, 16.0)
	_put_u32(metrics, 1)  # glyph count
	_put_u16(metrics, 65)  # 'A'
	_put_u32(metrics, 2)  # record count (sentinel + 1)
	for record in 2:
		_put_f32(metrics, 0.0 if record == 0 else 0.0)
		_put_f32(metrics, 0.0 if record == 0 else 0.0)
		_put_f32(metrics, 0.0 if record == 0 else 0.5)
		_put_f32(metrics, 0.0 if record == 0 else 0.5)
		_put_u16(metrics, 0)
		_put_u16(metrics, 0 if record == 0 else 8)
		_put_u16(metrics, 0 if record == 0 else 8)
		_put_u16(metrics, 38 if record == 0 else 0)
	var font_result: Dictionary = JCHudArt.font_from_metrics(atlas, metrics, "smoke.abc")
	if not _check(str(font_result.get("disposition", "")) == "ok"
			and font_result.get("font", null) is FontFile
			and int(font_result.get("glyphs", 0)) == 1,
			"hud: bitmap font %s" % [font_result.get("error", "")]):
		return false
	# A bad metrics table is a structured error, never a crash.
	var bad: Dictionary = JCHudArt.font_from_metrics(atlas, PackedByteArray(), "bad.abc")
	if not _check(str(bad.get("disposition", "")) == "error"
			and bad.get("font", null) == null
			and not str(bad.get("error", "")).is_empty(),
			"hud: bad metrics"):
		return false
	return true


# --- world texture assignment (synthetic; docs 4.3) ----------------------------

# The synthetic RBM material (_put_material_prefix) names "a.dds" as its first
# texture slot, so texture_assets keyed "a.dds" resolve exactly.
func _test_world_textures() -> bool:
	var dds := _dds_a8r8g8b8(4, 4)
	# Resolved: every placed material's first non-empty slot decodes to the
	# asset's ImageTexture albedo.
	var result: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {}, {"a.dds": dds})
	if not _check(str(result.get("disposition", "")) == "ok",
			"world textures: disposition %s" % [result.get("disposition")]):
		return false
	var textures: Dictionary = result.get("textures", {})
	if not _check(str(textures.get("disposition", "")) == "ok",
			"world textures: report disposition %s" % [textures.get("disposition")]):
		return false
	var entries: Array = textures.get("entries", [])
	# Two placed records (crate_a, flip), one material each.
	if not _check(entries.size() == 2, "world textures: entries %d" % [entries.size()]):
		return false
	if not _check(int(textures.get("decoded_count", -1)) == 2
			and int(textures.get("missing_count", -1)) == 0
			and int(textures.get("decode_failed_count", -1)) == 0
			and int(textures.get("no_slot_count", -1)) == 0,
			"world textures: counts %s" % [textures]):
		return false
	for entry in entries:
		if not _check(str(entry.get("disposition")) == "decoded"
				and str(entry.get("provenance")) == "decoded"
				and str(entry.get("slot_name")) == "a.dds"
				and str(entry.get("matched_key")) == "a.dds"
				and int(entry.get("slot_index")) == 0
				and int(entry.get("width")) == 4 and int(entry.get("height")) == 4
				and int(entry.get("mip_count")) == 1 and int(entry.get("face_count")) == 1
				and not bool(entry.get("cube"))
				and str(entry.get("format_name")) == "A8R8G8B8"
				and str(entry.get("reason")) == "",
				"world textures: entry %s" % [entry]):
			return false
		# W2.1 additive keys: the fixture material ("Diffuse") maps to
		# jc_diffuse, so the entry reports the shader kind and plan.
		if not _check(str(entry.get("shader")) == "res://shaders/jc_diffuse.gdshader"
				and str(entry.get("material_kind")) == "shader"
				and str(entry.get("blend_policy")) == "opaque",
				"world textures: W2.1 entry keys %s" % [entry]):
			return false
	var world: Variant = result.get("root")
	if not _check(world != null and world is Node3D, "world textures: root"):
		return false
	root.add_child(world)
	var instance: Variant = world.get_node("WorldInstance_%d" % 0x11110001)
	if not _check(instance != null and instance is MeshInstance3D, "world textures: instance"):
		return false
	# W2.1: the texture path upgrades mapped families to a ShaderMaterial
	# (docs/decoding-reference.md section 5.7): the decoded texture rides on
	# texture_diffuse instead of a StandardMaterial3D albedo.
	var material: Variant = instance.mesh.surface_get_material(0)
	if not _check(material != null and material is ShaderMaterial, "world textures: material"):
		return false
	var shader_material: ShaderMaterial = material
	if not _check(shader_material.get_shader() != null
			and shader_material.get_shader().resource_path
				== "res://shaders/jc_diffuse.gdshader",
			"world textures: shader %s" % [shader_material.get_shader()]):
		return false
	var albedo: Variant = shader_material.get_shader_parameter("texture_diffuse")
	if not _check(albedo != null and albedo is ImageTexture, "world textures: albedo texture"):
		return false
	if not _check(albedo.get_width() == 4 and albedo.get_height() == 4,
			"world textures: albedo dimensions %dx%d" % [albedo.get_width(), albedo.get_height()]):
		return false
	if not _check(str(material.get_meta("albedo_provenance")) == "decoded"
			and str(material.get_meta("albedo_texture_slot")) == "a.dds",
			"world textures: material meta"):
		return false

	# Unresolvable: the asset is keyed differently; the slot falls back to the
	# diagnostic checker with a reported reason (never silently original).
	var missing_result: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {}, {"other.dds": dds})
	var missing_textures: Dictionary = missing_result.get("textures", {})
	var missing_entries: Array = missing_textures.get("entries", [])
	if not _check(str(missing_textures.get("disposition", "")) == "ok"
			and missing_entries.size() == 2
			and int(missing_textures.get("missing_count", -1)) == 2,
			"world textures: missing counts %s" % [missing_textures]):
		return false
	for entry in missing_entries:
		if not _check(str(entry.get("disposition")) == "missing"
				and str(entry.get("provenance")) == "fallback"
				and str(entry.get("slot_name")) == "a.dds"
				and str(entry.get("matched_key")) == ""
				and str(entry.get("reason")).find("a.dds") >= 0,
				"world textures: missing entry %s" % [entry]):
			return false
	var missing_world: Variant = missing_result.get("root")
	if not _check(missing_world != null, "world textures: missing root"):
		return false
	var missing_instance: Variant = missing_world.get_node("WorldInstance_%d" % 0x11110001)
	var missing_material: Variant = missing_instance.mesh.surface_get_material(0)
	# W2.1: the mapped family keeps its ShaderMaterial; the diagnostic checker
	# stands in for texture_diffuse (provenance "fallback", docs section 4.3)
	# — never presented as original art.
	if not _check(missing_material != null and missing_material is ShaderMaterial,
			"world textures: missing material kind"):
		return false
	var missing_albedo: Variant = (missing_material as ShaderMaterial) \
			.get_shader_parameter("texture_diffuse")
	if not _check(missing_albedo != null and missing_albedo is ImageTexture
			and missing_albedo.get_width() == 8 and missing_albedo.get_height() == 8,
			"world textures: missing albedo is the 8x8 checker"):
		return false
	if not _check(str(missing_material.get_meta("albedo_provenance")) == "fallback"
			and str(missing_material.get_meta("albedo_missing_reason")) != "",
			"world textures: missing material meta"):
		return false
	missing_world.free()

	# Malformed DDS at the resolvable key: decode failure -> checker + reason.
	var broken_dds := _dds_a8r8g8b8(4, 4)
	broken_dds[0] = 0x00  # break the "DDS " magic
	var broken_result: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {}, {"a.dds": broken_dds})
	var broken_textures: Dictionary = broken_result.get("textures", {})
	var broken_entries: Array = broken_textures.get("entries", [])
	if not _check(broken_entries.size() == 2
			and int(broken_textures.get("decode_failed_count", -1)) == 2,
			"world textures: decode failed counts %s" % [broken_textures]):
		return false
	for entry in broken_entries:
		if not _check(str(entry.get("disposition")) == "decode_failed"
				and str(entry.get("provenance")) == "fallback"
				and str(entry.get("reason")).find("decode failed") >= 0,
				"world textures: broken entry %s" % [entry]):
			return false
	var broken_world: Variant = broken_result.get("root")
	broken_world.free()

	# No texture assets: assignment is skipped, materials stay untextured and
	# the report says "absent" (no fallback invented).
	var absent_result: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {})
	if not _check(str(absent_result.get("textures", {}).get("disposition", "")) == "absent",
			"world textures: absent report"):
		return false
	var absent_world: Variant = absent_result.get("root")
	var absent_instance: Variant = absent_world.get_node("WorldInstance_%d" % 0x11110001)
	var absent_material: Variant = absent_instance.mesh.surface_get_material(0)
	# W2.1: without texture_assets the assignment is skipped entirely — the
	# mesh bridge's StandardMaterial3D placeholder stands (no upgrade, no
	# fallback invented).
	if not _check(absent_material is StandardMaterial3D, "world textures: absent kind"):
		return false
	if not _check(absent_material.albedo_texture == null, "world textures: absent albedo null"):
		return false
	absent_world.free()

	# Determinism: the same inputs rebuild the same scene hash and the same
	# texture assignments.
	var again: Dictionary = JCWorldAssembler.build_beach_frame_scene(
		_world_blo_bytes(), _world_lod_assets(), _world_rbm_assets(), {}, {"a.dds": dds})
	if not _check(int(again.get("plan", {}).get("scene_hash", -1))
			== int(result.get("plan", {}).get("scene_hash", -2)),
			"world textures: scene_hash determinism"):
		return false
	if not _check(again.get("textures", {}).get("entries", []) == entries,
			"world textures: entry determinism"):
		return false
	var again_root: Variant = again.get("root")
	again_root.free()
	return true


# --- W2.1 material plan tests --------------------------------------------------
# The family -> shader plan (docs/decoding-reference.md section 5.7): the mesh
# bridge report carries it, JCGameBridge.material_plan() exposes the table,
# JCMaterialBuilder materializes ShaderMaterials for mapped families and keeps
# the StandardMaterial3D fallback for unmapped ones, and the world texture
# path upgrades mapped surfaces (diffuse + normal slots, env-cube note).

func _test_material_plan() -> bool:
	# 1. The mesh bridge report carries the material plan; the surface
	#    material stays the basic StandardMaterial3D (the shader upgrade lives
	#    on the world assembler's texture path).
	var cube: Dictionary = JCMeshBridge.build_from_rbm_bytes(_cube_bytes(false))
	if not _check(str(cube.get("disposition", "")) == "ok", "material plan: cube disposition"):
		return false
	var cube_materials: Array = cube.get("materials", [])
	if not _check(cube_materials.size() == 1, "material plan: descriptor count"):
		return false
	var descriptor: Dictionary = cube_materials[0]
	if not _check(str(descriptor.get("shader", "")) == "res://shaders/jc_diffuse.gdshader",
			"material plan: Diffuse shader %s" % [descriptor.get("shader")]):
		return false
	if not _check(str(descriptor.get("material_family", "")) == "Diffuse"
			and str(descriptor.get("blend_policy", "")) == "opaque"
			and str(descriptor.get("plan_provenance", "")) == "decoded",
			"material plan: Diffuse plan keys %s" % [descriptor]):
		return false
	if not _check(not bool(descriptor.get("env_cube", true)),
			"material plan: Diffuse env cube"):
		return false
	var flags: Dictionary = descriptor.get("vertex_color_flags", {})
	if not _check(not bool(flags.get("color0", true)) and not bool(flags.get("basis", true)),
			"material plan: Diffuse vertex colour flags"):
		return false
	if not _check((cube.get("mesh") as ArrayMesh).surface_get_material(0) is StandardMaterial3D,
			"material plan: mesh keeps the basic material"):
		return false

	# The FacadeBump fixture: env cube + normal slot 3 + basis flag (§5.7).
	var bump: Dictionary = JCMeshBridge.build_from_rbm_bytes(_bump_bytes())
	if not _check(str(bump.get("disposition", "")) == "ok", "material plan: bump disposition"):
		return false
	var bump_descriptor: Dictionary = (bump.get("materials", []) as Array)[0]
	if not _check(str(bump_descriptor.get("shader", ""))
			== "res://shaders/jc_facade_bump.gdshader"
			and bool(bump_descriptor.get("env_cube", false))
			and int(bump_descriptor.get("normal_slot", -1)) == 3,
			"material plan: FacadeBump plan keys %s" % [bump_descriptor]):
		return false

	# 2. JCGameBridge.material_plan(): the mapping table shape + pins.
	var plan: Dictionary = JCGameBridge.material_plan()
	var families: Dictionary = plan.get("families", {})
	var fallbacks: Array = plan.get("fallback_families", [])
	if not _check(families.size() == int(plan.get("family_count", -1))
			and int(plan.get("mapped_count", -1)) == families.size() - fallbacks.size(),
			"material plan: table counts %s" % [plan.get("family_count")]):
		return false
	if not _check(str(families.get("Diffuse", {}).get("shader", ""))
			== "res://shaders/jc_diffuse.gdshader"
			and str(families.get("Road", {}).get("shader", "x")) == ""
			and bool(families.get("Window", {}).get("env_cube", false)),
			"material plan: table pins"):
		return false
	if not _check(int(plan.get("hash", -1))
			== int(JCGameBridge.material_plan().get("hash", -2)),
			"material plan: hash determinism"):
		return false

	# 3. JCMaterialBuilder: mapped -> ShaderMaterial, unmapped -> fallback.
	var built: Dictionary = JCMaterialBuilder.build_shader_material(
			"Diffuse", null, false, null, null)
	if not _check(bool(built.get("built", false))
			and built.get("material") is ShaderMaterial
			and (built.get("material") as ShaderMaterial).get_shader().resource_path
				== "res://shaders/jc_diffuse.gdshader",
			"material plan: builder Diffuse %s" % [built.get("reason", "")]):
		return false
	var road: Dictionary = JCMaterialBuilder.build_shader_material(
			"Road", null, false, null, null)
	if not _check(not bool(road.get("built", true))
			and str(road.get("kind", "")) == "standard",
			"material plan: builder Road fallback"):
		return false

	# 4. The world texture path upgrades a mapped family: FacadeBump with
	#    both slots filled -> jc_facade_bump ShaderMaterial with diffuse +
	#    normal textures; the entry reports the normal slot resolution and
	#    the env-cube gap (no cube supplied in the smoke run).
	var dds := _dds_a8r8g8b8(4, 4)
	var world: Dictionary = JCWorldAssembler.build_beach_frame_scene(
			_world_blo_bytes(), _world_lod_assets(),
			{"crate_a.rbm": _bump_bytes_with_normal(), "flip.rbm": _bump_bytes_with_normal()},
			{}, {"a.dds": dds, "d.dds": dds})
	if not _check(str(world.get("disposition", "")) == "ok", "material plan: world disposition"):
		return false
	var world_root: Variant = world.get("root")
	if not _check(world_root != null, "material plan: world root"):
		return false
	var instance: Variant = world_root.get_node("WorldInstance_%d" % 0x11110001)
	if not _check(instance != null and instance is MeshInstance3D, "material plan: instance"):
		return false
	var surface_material: Variant = instance.mesh.surface_get_material(0)
	if not _check(surface_material != null and surface_material is ShaderMaterial,
			"material plan: facade material kind"):
		return false
	var facade_material: ShaderMaterial = surface_material
	if not _check(facade_material.get_shader().resource_path
			== "res://shaders/jc_facade_bump.gdshader",
			"material plan: facade shader %s" % [facade_material.get_shader()]):
		return false
	var normal: Variant = facade_material.get_shader_parameter("texture_normal")
	if not _check(normal != null and normal is ImageTexture and normal.get_width() == 4,
			"material plan: facade normal texture"):
		return false
	var entries: Array = (world.get("textures", {}) as Dictionary).get("entries", [])
	if not _check(entries.size() == 2
			and str(entries[0].get("material_kind")) == "shader"
			and int(entries[0].get("normal_slot")) == 3
			and str(entries[0].get("normal_disposition")) == "decoded"
			and str(entries[0].get("shader")) == "res://shaders/jc_facade_bump.gdshader",
			"material plan: facade entries %s" % [entries[0]]):
		return false
	if not _check(str(entries[0].get("note", "")).find("env cube") >= 0,
			"material plan: env cube note %s" % [entries[0].get("note")]):
		return false
	world_root.free()
	return true


func _test_terrain_material() -> bool:
	# W2.2 terrain rendering (playability plan W2.2; docs/decoding-reference.
	# md sections 5.1/5.2/5.3/5.6/5.7/5.10): the terrain render report shape +
	# pins, the jc_terrain_ps11 / jc_terrain_detail_overlay ShaderMaterial
	# builds (synthetic textures only — no corpus, no wall clock) and the
	# deterministic sun setup. The corpus census lives in
	# tests/cpp/test_streaming_wiring.cpp.
	if not _check(ClassDB.class_exists("JCMaterialBuilder")
			and ClassDB.class_exists("JCGameBridge"),
			"terrain material: classes not registered"):
		return false
	# 1. The report: shape + pins + hash determinism.
	var report: Dictionary = JCGameBridge.terrain_render_report()
	var families: Dictionary = report.get("families", {})
	if not _check(families.size() == int(report.get("family_count", -1))
			and int(report.get("mapped_count", -1)) == families.size(),
			"terrain material: report counts %s" % [report.get("family_count")]):
		return false
	var terrain_row: Dictionary = families.get("Terrain", {})
	var overlay_row: Dictionary = families.get("TerrainDetailHighEnd", {})
	if not _check(str(terrain_row.get("shader", ""))
			== "res://shaders/jc_terrain_ps11.gdshader"
			and str(terrain_row.get("blend_policy", "")) == "opaque"
			and str(terrain_row.get("provenance", "")) == "decoded",
			"terrain material: Terrain row %s" % [terrain_row]):
		return false
	if not _check(str(overlay_row.get("shader", ""))
			== "res://shaders/jc_terrain_detail_overlay.gdshader"
			and str(overlay_row.get("blend_policy", "")) == "alpha_blend"
			and bool(overlay_row.get("detail_overlay", false)),
			"terrain material: overlay row %s" % [overlay_row]):
		return false
	var terrain_slots: Dictionary = terrain_row.get("texture_slots", {})
	var overlay_slots: Dictionary = overlay_row.get("texture_slots", {})
	if not _check(int(terrain_slots.get("detail", {}).get("record_id", -1)) == 3939513569
			and is_equal_approx(float(terrain_slots.get("detail", {}).get("uv_scale", 0.0)), 8.0)
			and str(terrain_slots.get("weight", {}).get("source", "")) == "chunk_weight",
			"terrain material: §5.2 slots %s" % [terrain_slots]):
		return false
	if not _check(int(overlay_slots.get("overlay", {}).get("record_id", -1)) == 1263544629
			and is_equal_approx(float(overlay_slots.get("overlay", {}).get("uv_scale", 0.0)), 4.0),
			"terrain material: §5.6 slots %s" % [overlay_slots]):
		return false
	if not _check(report.get("layer_channel_offsets", []) == [2, 1, 0, 3, 6, 5, 4, 7],
			"terrain material: §5.3 layer offsets"):
		return false
	if not _check(str(report.get("detail_overlay", {}).get("policy", "")) == "opt_in",
			"terrain material: overlay policy (§5.6)"):
		return false
	# The report carries C++ floats; approximate element-wise comparison
	# (exact equality would fail on the float -> double conversion).
	var sun_terrain: Dictionary = report.get("sun", {}).get("terrain", {})
	var sun_ok: bool = str(sun_terrain.get("provenance", "")) == "decoded"
	var sun_expected: Array = [[0.276105, 0.295636, 0.272198], [0.386907, 0.360614, 0.350512],
			[0.293697, 0.813998, 0.501149]]
	var sun_fields: Array = ["ambient", "diffuse", "to_sun"]
	for i: int in range(3):
		var values: Array = sun_terrain.get(sun_fields[i], [])
		if values.size() != 3:
			sun_ok = false
			break
		for axis: int in range(3):
			if not is_equal_approx(float(values[axis]), float(sun_expected[i][axis])):
				sun_ok = false
	if not _check(sun_ok, "terrain material: §5.2 sun %s" % [sun_terrain]):
		return false
	if not _check(str(report.get("sun", {}).get("sky", {}).get("provenance", "")) == "native",
			"terrain material: §5.10 sky native"):
		return false
	var light: Dictionary = report.get("sun", {}).get("directional_light", {})
	var light_color: Array = light.get("color", [])
	var light_color_ok: bool = light_color.size() == 3
	for axis: int in range(3):
		if (light_color_ok
				and not is_equal_approx(float(light_color[axis]), float([1.0, 0.96, 0.88][axis]))):
			light_color_ok = false
	if not _check(str(light.get("provenance", "")) == "native"
			and is_equal_approx(float(light.get("energy", 0.0)), 0.85)
			and light_color_ok,
			"terrain material: directional light %s" % [light]):
		return false
	if not _check(int(report.get("hash", -1))
			== int(JCGameBridge.terrain_render_report().get("hash", -2)),
			"terrain material: hash determinism"):
		return false
	# No uniform gaps on either terrain shader (the plan sets only declared
	# uniforms; the gdshaders declare them all).
	if not _check((terrain_row.get("uniform_gaps", []) as Array).is_empty()
			and (overlay_row.get("uniform_gaps", []) as Array).is_empty(),
			"terrain material: uniform gaps %s %s" % [terrain_row.get("uniform_gaps"),
				overlay_row.get("uniform_gaps")]):
		return false
	# 2. The ps_1.1 material builds with synthetic textures: ShaderMaterial,
	#    the mapped shader path, the decoded sun uniforms, no invented ones.
	var texture := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	texture.fill(Color(0.25, 0.5, 0.75, 1.0))
	var tex := ImageTexture.create_from_image(texture)
	var built: Dictionary = JCMaterialBuilder.build_terrain_ps11_material(
			tex, tex, tex, false, false, false)
	if not _check(bool(built.get("built", false))
			and built.get("material") is ShaderMaterial,
			"terrain material: ps11 built %s" % [built.get("reason", "")]):
		return false
	var ps11: ShaderMaterial = built.get("material")
	if not _check(ps11.get_shader().resource_path
			== "res://shaders/jc_terrain_ps11.gdshader"
			and str(ps11.get_meta("material_provenance")) == "decoded"
			and is_equal_approx(float(ps11.get_shader_parameter("detail_uv_scale")), 8.0),
			"terrain material: ps11 material %s" % [ps11.get_shader()]):
		return false
	var ps11_sun: Vector3 = ps11.get_shader_parameter("sun_ambient")
	if not _check(is_equal_approx(ps11_sun.x, 0.276105)
			and is_equal_approx(ps11_sun.y, 0.295636)
			and is_equal_approx(ps11_sun.z, 0.272198),
			"terrain material: ps11 sun_ambient (§5.2)"):
		return false
	# No invented uniforms: the ps_1.1 material sets only its own declared
	# samplers/constants; the overlay family's uniforms stay unset (the
	# builder sets only what the shader declares — shader_has_uniform).
	if not _check(ps11.get_shader_parameter("texture_overlay") == null
			and ps11.get_shader_parameter("overlay_c20") == null
			and ps11.get_shader_parameter("color4_x") == null,
			"terrain material: ps11 sets no overlay uniforms"):
		return false
	# 3. The overlay material builds; the white 1x1 mask fallback binds.
	var overlay_built: Dictionary = JCMaterialBuilder.build_terrain_overlay_material(
			tex, null, false, 1.0)
	if not _check(bool(overlay_built.get("built", false))
			and overlay_built.get("material") is ShaderMaterial,
			"terrain material: overlay built %s" % [overlay_built.get("reason", "")]):
		return false
	var overlay_material: ShaderMaterial = overlay_built.get("material")
	var mask: Variant = overlay_material.get_shader_parameter("shadow_mask")
	if not _check(overlay_material.get_shader().resource_path
			== "res://shaders/jc_terrain_detail_overlay.gdshader"
			and str(overlay_material.get_meta("detail_overlay_policy")) == "opt_in"
			and mask != null and mask is Texture2D
			and (mask as Texture2D).get_width() == 1,
			"terrain material: overlay material (§5.6 white mask)"):
		return false
	# 4. Missing bytes stand the diagnostic checker in (fallback, §4.3).
	var missing: Dictionary = JCMaterialBuilder.build_terrain_ps11_material(
			null, null, null, true, true, true)
	if not _check(bool(missing.get("built", false))
			and missing.get("material") is ShaderMaterial,
			"terrain material: missing-texture built"):
		return false
	var checker: Variant = (missing.get("material") as ShaderMaterial) \
			.get_shader_parameter("texture_base")
	if not _check(checker != null and checker is Texture2D
			and (checker as Texture2D).get_width() == 8
			and (checker as Texture2D).get_height() == 8,
			"terrain material: checker stands in"):
		return false
	return true


# --- Mission VM bridge fixture and tests ------------------------------------
# Synthetic Raw Property mission `.bl` bytes only (same nested-hashed-child
# layout as the shipped missions); no original assets. Hashed ids are the
# documented mission_property ids (docs/decoding-reference.md sections 8.1/
# 8.2/8.2.1/2.8); they stay numeric everywhere.

const MISSION_CLASS_ID := 4019264788            # 0xEF91 1D14 (class)
const MISSION_OBJECTIVE_KEY_ID := 2804470155    # 0xA728 D18B
const MISSION_OBJECTIVE_ADD_ID := 3089924544    # 0xB82C 81C0
const MISSION_OBJECTIVE_COMPLETE_ID := 1590075717 # 0x5EC6 A145
const MISSION_SPAWN_TEMPLATE_ID := 0x8EB5AFF2   # `.ee` template
const MISSION_DIALOG_SOUND_ID := 0xA2731689     # sound asset
const MISSION_DIALOG_START_ID := 0xB22EAFFD     # start tokens
const MISSION_TIMER_LISTEN_ID := 0xDB362651     # listened events
const MISSION_TIMER_FIRE_ID := 0x2B42CEE8       # fired events
const MISSION_TIMER_DELAY_ID := 0xEB84C689      # delay seconds (f32)


func _mission_var_string(text: String) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 3) # variant type 3: u16 length + bytes
	_put_u16(bytes, text.length())
	bytes.append_array(text.to_ascii_buffer())
	return bytes


func _mission_var_f32(value: float) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 2) # variant type 2: Float32
	_put_f32(bytes, value)
	return bytes


func _mission_field(id: int, variant: PackedByteArray) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u32(bytes, id)
	bytes.append_array(variant)
	return bytes


func _mission_root(fields: Array) -> PackedByteArray:
	# Inner node: the hashed-variant field list.
	var inner := PackedByteArray()
	_put_u8(inner, 1) # section_count
	_put_u16(inner, 5) # type 5: hashed variants
	_put_u16(inner, fields.size())
	for field: PackedByteArray in fields:
		inner.append_array(field)
	# Outer node: one hashed child holding the fields (the shipped layout).
	var outer := PackedByteArray()
	_put_u8(outer, 1) # section_count
	_put_u16(outer, 4) # type 4: hashed children
	_put_u16(outer, 1)
	_put_u32(outer, 0x1FF2AF9A) # arbitrary hashed child id
	outer.append_array(inner)
	return outer


func _mission_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	# Root 0: CObjective (key + add/complete event lists).
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CObjective")),
		_mission_field(MISSION_OBJECTIVE_KEY_ID, _mission_var_string("smoke_key")),
		_mission_field(MISSION_OBJECTIVE_ADD_ID, _mission_var_string("smoke_add_1")),
		_mission_field(MISSION_OBJECTIVE_COMPLETE_ID, _mission_var_string("smoke_done")),
	]))
	# Root 1: CAgentSpawnPoint (present spawn: no spawn trigger tokens).
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CAgentSpawnPoint")),
		_mission_field(MISSION_SPAWN_TEMPLATE_ID, _mission_var_string("smoke_agent.ee")),
	]))
	# Root 2: CDialog (sound asset + start tokens).
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CDialog")),
		_mission_field(MISSION_DIALOG_SOUND_ID, _mission_var_string("smoke_line.sob")),
		_mission_field(MISSION_DIALOG_START_ID, _mission_var_string("smoke_talk")),
	]))
	# Root 3: CTimerObject (listen/fire tokens, 0.5 s delay).
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CTimerObject")),
		_mission_field(MISSION_TIMER_LISTEN_ID, _mission_var_string("smoke_listen")),
		_mission_field(MISSION_TIMER_FIRE_ID, _mission_var_string("smoke_fired")),
		_mission_field(MISSION_TIMER_DELAY_ID, _mission_var_f32(0.5)),
	]))
	return bytes


func _test_mission_bridge() -> bool:
	# A fresh bridge before load: every step returns empty, hash is 0.
	var bridge := JCMissionBridge.new()
	if bridge == null:
		_fail("JCMissionBridge.new() returned null")
		return false
	if not _check(bridge.state_hash() == 0, "mission: unloaded state_hash"):
		return false
	if not _check(bridge.start_level().is_empty(), "mission: unloaded start_level"):
		return false
	if not _check(bridge.advance(10).is_empty(), "mission: unloaded advance"):
		return false
	if not _check(bridge.process_token({}).is_empty(), "mission: unloaded process_token"):
		return false
	bridge.reset() # no-op while unloaded

	var result: Dictionary = bridge.load_mission(_mission_bytes())
	if not _check(str(result.get("disposition", "")) == "ok",
			"mission: disposition %s" % [result.get("disposition")]):
		return false
	if not _check(int(result.get("object_count", -1)) == 4,
			"mission: object_count %s" % [result.get("object_count")]):
		return false
	if not _check(int(result.get("objective_count", -1)) == 1,
			"mission: objective_count %s" % [result.get("objective_count")]):
		return false
	if not _check((result.get("error", {}) as Dictionary).is_empty(),
			"mission: error dict not empty"):
		return false

	# start_level emits the present spawn as a Dictionary with exactly the
	# five WorldCommand fields from mission_tokens.hpp.
	var spawns: Array = bridge.start_level()
	if not _check(spawns.size() == 1, "mission: start_level size %d" % [spawns.size()]):
		return false
	var spawn: Dictionary = spawns[0]
	if not _check(str(spawn.get("kind", "")) == "spawn_agent"
			and str(spawn.get("subject", "")) == "smoke_agent.ee"
			and int(spawn.get("source_object", -1)) == 1
			and int(spawn.get("tick", -1)) == 0
			and int(spawn.get("sequence", -1)) == 0,
			"mission: spawn command %s" % [spawn]):
		return false
	if not _check(bridge.start_level().is_empty(), "mission: start_level not idempotent"):
		return false

	# process_token: a dialog start emits play_audio with the sound asset.
	var hash_after_load: int = bridge.state_hash()
	var talk: Array = bridge.process_token(
		{"text": "smoke_talk", "origin": "", "sequence": 1, "tick": 0})
	if not _check(talk.size() == 1, "mission: talk size %d" % [talk.size()]):
		return false
	var audio: Dictionary = talk[0]
	if not _check(str(audio.get("kind", "")) == "play_audio"
			and str(audio.get("subject", "")) == "smoke_line.sob"
			and int(audio.get("source_object", -1)) == 2
			and int(audio.get("sequence", -1)) == 1,
			"mission: audio command %s" % [audio]):
		return false
	if not _check(bridge.process_token({"text": "smoke_add_1"}).is_empty(),
			"mission: objective add commands"):
		return false
	if not _check(bridge.process_token({"text": "smoke_listen"}).is_empty(),
			"mission: timer listen commands"):
		return false
	# State-changing tokens are visible in the canonical hash.
	if not _check(bridge.state_hash() != hash_after_load,
			"mission: hash unchanged after state change"):
		return false

	# advance: the 0.5 s timer at 120 Hz fires at tick 60, one tick short of
	# the deadline changes nothing.
	if not _check(bridge.advance(59).is_empty(), "mission: early advance emitted commands"):
		return false
	if not _check(bridge.advance(1).is_empty(), "mission: timer advance emitted commands"):
		return false

	# An unknown token is retained verbatim in the unhandled report; the
	# timer's fire token chains through the pending queue the same way.
	if not _check(bridge.process_token({"text": "bogus"}).is_empty(),
			"mission: bogus token commands"):
		return false
	var report: Dictionary = bridge.unhandled_report()
	var retained: Array = report.get("tokens", [])
	if not _check(retained.size() == 2, "mission: unhandled tokens %s" % [retained]):
		return false
	var fired: Dictionary = retained[0]
	if not _check(str(fired.get("text", "")) == "smoke_fired"
			and int(fired.get("tick", -1)) == 60
			and str(fired.get("system", "")) == "unknown",
			"mission: retained fire token %s" % [fired]):
		return false
	var bogus: Dictionary = retained[1]
	if not _check(str(bogus.get("text", "")) == "bogus"
			and str(bogus.get("origin", "")) == ""
			and int(bogus.get("sequence", -1)) == 0
			and int(bogus.get("tick", -1)) == 0
			and str(bogus.get("system", "")) == "unknown",
			"mission: retained bogus token %s" % [bogus]):
		return false
	var counts: Dictionary = report.get("counts", {})
	if not _check(int(counts.get("unknown", -1)) == 2, "mission: unhandled counts %s" % [counts]):
		return false

	# Determinism: two fresh bridges driven by identical sequences produce
	# identical command logs and identical state hashes.
	var logs: Array = []
	for unused in range(2):
		var inst := JCMissionBridge.new()
		inst.load_mission(_mission_bytes())
		var log: Array = inst.start_level()
		log.append_array(inst.process_token({"text": "smoke_talk"}))
		log.append_array(inst.process_token({"text": "smoke_add_1"}))
		log.append_array(inst.process_token({"text": "smoke_listen"}))
		log.append_array(inst.advance(60))
		log.append_array(inst.process_token({"text": "bogus"}))
		logs.append([log, inst.state_hash()])
	if not _check(logs[0] == logs[1], "mission: determinism mismatch %s" % [logs]):
		return false

	# reset() returns the session to fresh post-load state.
	var fresh := JCMissionBridge.new()
	fresh.load_mission(_mission_bytes())
	bridge.reset()
	if not _check(bridge.state_hash() == fresh.state_hash(), "mission: reset hash"):
		return false
	if not _check(bridge.start_level().size() == 1, "mission: reset start_level"):
		return false
	if not _check(bridge.unhandled_report().get("tokens", []).is_empty(),
			"mission: reset unhandled report"):
		return false
	return true


func _test_mission_invalid() -> bool:
	# Malformed bytes: disposition "error" + a structured error, never a
	# crash. The failed load leaves the session unloaded.
	var bridge := JCMissionBridge.new()
	var broken: Dictionary = bridge.load_mission(PackedByteArray([0x01, 0x05]))
	if not _check(str(broken.get("disposition", "")) == "error",
			"mission broken: disposition %s" % [broken.get("disposition")]):
		return false
	var error: Dictionary = broken.get("error", {})
	if not _check(not error.is_empty()
			and str(error.get("source", "")) == "mission"
			and str(error.get("reason", "")) != ""
			and str(error.get("formatted", "")) != ""
			and str(error.get("code", "")) in [
				"invalid_argument", "out_of_range", "malformed",
				"unsupported", "io", "unknown",
			],
			"mission broken: structured error %s" % [error]):
		return false
	if not _check(bridge.state_hash() == 0 and bridge.start_level().is_empty()
			and bridge.advance(5).is_empty()
			and bridge.process_token({"text": "x"}).is_empty(),
			"mission broken: failed load unloads session"):
		return false

	# Empty bytes are valid: an empty mission, not an error.
	var empty: Dictionary = JCMissionBridge.new().load_mission(PackedByteArray())
	if not _check(str(empty.get("disposition", "")) == "ok"
			and int(empty.get("object_count", -1)) == 0
			and int(empty.get("objective_count", -1)) == 0,
			"mission empty: %s" % [empty]):
		return false
	return true


# --- Physics bridge fixture and tests -----------------------------------------
# Synthetic body descriptions, static boxes and a synthetic PFX byte graph only;
# no original assets. The rigid-body world runs the pinned Jolt substrate and
# the capsule subsystem the decoded section 7.10 controller; both are
# deterministic, so two bridges driven by identical sequences must agree.

# PFX record magics + the no-parent sentinel (pfx_reader.hpp /
# pfx_shape_mapping.hpp); mirrored here so the smoke can build a graph.
const PFX_MAGIC_NAME := 0xF00D5A33
const PFX_MAGIC_NAME_END := 0xDEAD5A33
const PFX_MAGIC_DATA_A := 0xF00D0BEC
const PFX_MAGIC_DATA_A_END := 0xDEAD0BEC
const PFX_NO_PARENT := 0xFFFFFFFF


func _pfx_zeros(size: int) -> PackedByteArray:
	var bytes := PackedByteArray()
	for i in range(size):
		bytes.push_back(0)
	return bytes


func _pfx_put_u32_at(bytes: PackedByteArray, offset: int, value: int) -> void:
	bytes[offset + 0] = value & 0xFF
	bytes[offset + 1] = (value >> 8) & 0xFF
	bytes[offset + 2] = (value >> 16) & 0xFF
	bytes[offset + 3] = (value >> 24) & 0xFF


func _pfx_put_f32_at(bytes: PackedByteArray, offset: int, value: float) -> void:
	_pfx_put_u32_at(bytes, offset, _f32_bits_any(value))


func _pfx_name(bytes: PackedByteArray, index: int, name: String) -> void:
	_put_u32(bytes, PFX_MAGIC_NAME)
	_put_u32(bytes, 4 + name.length())
	_put_u32(bytes, index)
	bytes.append_array(name.to_utf8_buffer())
	_put_u32(bytes, PFX_MAGIC_NAME_END)


func _pfx_data_a(bytes: PackedByteArray, object: int, class_index: int,
		payload: PackedByteArray) -> void:
	_put_u32(bytes, PFX_MAGIC_DATA_A)
	_put_u32(bytes, payload.size())
	_put_u32(bytes, object)
	_put_u32(bytes, PFX_NO_PARENT)
	_put_u32(bytes, class_index)
	bytes.append_array(payload)
	_put_u32(bytes, PFX_MAGIC_DATA_A_END)


func _pfx_rb_payload(shape_object: int, motion: int, mass: float, pos_y: float) -> PackedByteArray:
	# A minimal hkRigidBody payload (docs section 7.2): shape reference,
	# position, identity rotation, mass and the motion-type byte.
	var payload := _pfx_zeros(0xC0)
	_pfx_put_u32_at(payload, 0x04, shape_object)  # shape reference
	_pfx_put_f32_at(payload, 0x20, 1.5)           # position x
	_pfx_put_f32_at(payload, 0x24, pos_y)         # position y
	_pfx_put_f32_at(payload, 0x28, -3.0)          # position z
	_pfx_put_f32_at(payload, 0x3C, 1.0)           # rotation w (identity)
	_pfx_put_f32_at(payload, 0xA0, mass)          # mass
	payload[0xB4] = motion & 0xFF                 # motion type (4 = dynamic)
	return payload


func _pfx_box_payload(hx: float, hy: float, hz: float) -> PackedByteArray:
	var payload := _pfx_zeros(0x20)
	_pfx_put_f32_at(payload, 0x04, 0.05)  # margin
	_pfx_put_f32_at(payload, 0x10, hx)    # half extents
	_pfx_put_f32_at(payload, 0x14, hy)
	_pfx_put_f32_at(payload, 0x18, hz)
	return payload


# A two-body graph: object 10 (dynamic hkRigidBody, motion 4, mass 200) with
# box shape object 11, plus object 12 (unmapped motion 0) with box shape 13.
# Object 10 maps; object 12 skips with a named reason.
func _physics_pfx_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	# Header: "PFX\0" + version(1) + count(1) + 56 reserved zero bytes.
	bytes.append_array("PFX".to_utf8_buffer())
	bytes.push_back(0)
	_put_u32(bytes, 1)
	_put_u32(bytes, 1)
	for i in range(56):
		bytes.push_back(0)
	_pfx_name(bytes, 0, "hkRigidBody")
	_pfx_name(bytes, 1, "hkBoxShape")
	_pfx_data_a(bytes, 10, 0, _pfx_rb_payload(11, 4, 200.0, 2.25))
	_pfx_data_a(bytes, 11, 1, _pfx_box_payload(0.5, 0.5, 0.5))
	_pfx_data_a(bytes, 12, 0, _pfx_rb_payload(13, 0, 200.0, 5.0))
	_pfx_data_a(bytes, 13, 1, _pfx_box_payload(0.25, 0.25, 0.25))
	return bytes


func _physics_ground_desc() -> Dictionary:
	return {
		"shape": "box", "motion": "static",
		"box_half_extents": [40.0, 0.5, 40.0],
		"position": [0.0, -0.5, 0.0],
		"rotation": [0.0, 0.0, 0.0, 1.0],
	}


func _physics_box_desc(position: Array, mass: float) -> Dictionary:
	return {
		"shape": "box", "motion": "dynamic",
		"box_half_extents": [0.5, 0.5, 0.5],
		"position": position,
		"rotation": [0.0, 0.0, 0.0, 1.0],
		"mass": mass,
	}


func _physics_sphere_desc(position: Array, radius: float, mass: float) -> Dictionary:
	return {
		"shape": "sphere", "motion": "dynamic",
		"sphere_radius": radius,
		"position": position,
		"rotation": [0.0, 0.0, 0.0, 1.0],
		"mass": mass,
	}


func _test_physics_bridge() -> bool:
	var bridge := JCPhysicsBridge.new()
	if bridge == null:
		_fail("JCPhysicsBridge.new() returned null")
		return false
	if not _check(bridge.body_count() == 0, "physics: initial body_count"):
		return false

	# Static ground (top at y=0), a dynamic box and a dynamic sphere.
	var ground: Dictionary = bridge.add_body(_physics_ground_desc())
	if not _check(str(ground.get("disposition", "")) == "ok"
			and int(ground.get("handle", -1)) == 0,
			"physics: ground add %s" % [ground]):
		return false
	var box: Dictionary = bridge.add_body(_physics_box_desc([0.0, 2.0, 0.0], 5.0))
	if not _check(str(box.get("disposition", "")) == "ok"
			and int(box.get("handle", -1)) == 1,
			"physics: box add %s" % [box]):
		return false
	var sphere: Dictionary = bridge.add_body(_physics_sphere_desc([2.0, 3.0, 0.0], 0.4, 2.0))
	if not _check(str(sphere.get("disposition", "")) == "ok"
			and int(sphere.get("handle", -1)) == 2,
			"physics: sphere add %s" % [sphere]):
		return false
	if not _check(bridge.body_count() == 3, "physics: body_count after adds"):
		return false

	# Settle: 252 ticks (2.1 s) at the fixed 1/120 s dt. Gravity pulls both
	# dynamic bodies down and the static ground holds them at rest height — a
	# body at rest stays at rest.
	for i in range(252):
		if not bridge.step():
			_fail("physics: step returned false (cache full)")
			return false

	var box_t: Dictionary = bridge.get_transform(1)
	if not _check(str(box_t.get("disposition", "")) == "ok",
			"physics: box transform disposition %s" % [box_t]):
		return false
	var box_pos: Array = box_t.get("position", [])
	if not _check(box_pos.size() == 3 and absf(box_pos[1] - 0.5) < 0.05,
			"physics: box rest y %s" % [box_pos]):
		return false
	var box_rot: Array = box_t.get("rotation", [])
	if not _check(box_rot.size() == 4, "physics: box rotation lanes %s" % [box_rot]):
		return false
	var sphere_t: Dictionary = bridge.get_transform(2)
	var sphere_pos: Array = sphere_t.get("position", [])
	if not _check(sphere_pos.size() == 3 and absf(sphere_pos[1] - 0.4) < 0.05,
			"physics: sphere rest y %s" % [sphere_pos]):
		return false

	# An out-of-range handle is a structured error, never a crash.
	var bad: Dictionary = bridge.get_transform(3)
	if not _check(str(bad.get("disposition", "")) == "error"
			and not (bad.get("error", {}) as Dictionary).is_empty(),
			"physics: out-of-range handle %s" % [bad]):
		return false

	# Determinism: a second bridge driven by the identical sequence produces
	# bit-identical transforms (deep Array equality over the raw floats).
	var other := JCPhysicsBridge.new()
	other.add_body(_physics_ground_desc())
	other.add_body(_physics_box_desc([0.0, 2.0, 0.0], 5.0))
	other.add_body(_physics_sphere_desc([2.0, 3.0, 0.0], 0.4, 2.0))
	for i in range(252):
		other.step()
	var other_box: Dictionary = other.get_transform(1)
	if not _check(box_t.get("position") == other_box.get("position")
			and box_t.get("rotation") == other_box.get("rotation"),
			"physics: determinism mismatch %s vs %s" % [box_t, other_box]):
		return false

	# Gravity round-trip: set then read back verbatim.
	var g_set: Dictionary = bridge.set_gravity([0.0, -22.0, 0.0])
	if not _check(str(g_set.get("disposition", "")) == "ok",
			"physics: set_gravity %s" % [g_set]):
		return false
	if not _check(bridge.gravity() == [0.0, -22.0, 0.0],
			"physics: gravity readback %s" % [bridge.gravity()]):
		return false
	return true


func _test_physics_bridge_capsule() -> bool:
	var bridge := JCPhysicsBridge.new()
	# A flat static ground box, top at y=0.
	var ground: Dictionary = bridge.add_capsule_static_box({
		"center": [0.0, -0.5, 0.0],
		"half_extents": [10.0, 0.5, 10.0],
		"rotation": [0.0, 0.0, 0.0, 1.0],
	})
	if not _check(str(ground.get("disposition", "")) == "ok"
			and int(ground.get("handle", -1)) == 0,
			"physics capsule: ground %s" % [ground]):
		return false
	if not _check(bridge.capsule_static_box_count() == 1,
			"physics capsule: static box count"):
		return false
	var created: Dictionary = bridge.create_capsule(0.35, 1.8)
	if not _check(str(created.get("disposition", "")) == "ok"
			and int(created.get("id", -1)) == 0,
			"physics capsule: create %s" % [created]):
		return false
	# Spawn with the feet on the ground (centre y = 0.9), grounded.
	var set_state: Dictionary = bridge.set_capsule_state(0, {
		"position": [0.0, 0.9, 0.0],
		"velocity": [0.0, 0.0, 0.0],
		"grounded": true,
	})
	if not _check(str(set_state.get("disposition", "")) == "ok",
			"physics capsule: set_state %s" % [set_state]):
		return false

	# Walk 120 ticks (1 s) at the decoded 6.5 m/s; grounded stays true and the
	# capsule covers one second of walk distance.
	var last: Dictionary = {}
	for i in range(120):
		last = bridge.capsule_step(0, {"direction": [1.0, 0.0, 0.0]})
		if not _check(str(last.get("disposition", "")) == "ok",
				"physics capsule: step %d %s" % [i, last]):
			return false
		var st: Dictionary = last.get("state", {})
		if not _check(bool(st.get("grounded", false)),
				"physics capsule: grounded lost at tick %d" % i):
			return false
	var final_pos: Array = (last.get("state", {}) as Dictionary).get("position", [])
	if not _check(final_pos.size() == 3 and absf(final_pos[0] - 6.5) < 0.05,
			"physics capsule: walk x %s" % [final_pos]):
		return false

	# Jump: an airborne arc that releases ground support and rises.
	var jump: Dictionary = bridge.capsule_step(0, {"jump": true})
	if not _check(str(jump.get("disposition", "")) == "ok",
			"physics capsule: jump %s" % [jump]):
		return false
	var jump_state: Dictionary = jump.get("state", {})
	if not _check(not bool(jump_state.get("grounded", true)),
			"physics capsule: jump should release ground"):
		return false
	var jump_pos: Array = jump_state.get("position", [])
	if not _check(jump_pos[1] > 0.9, "physics capsule: jump rise %s" % [jump_pos]):
		return false

	# Step-up: a fresh scene with a platform whose top is 0.5 m above the floor
	# (within the 0.6 m step). Walking into it steps the capsule up onto the top
	# instead of blocking; after 60 ticks it stands on the top (centre y 1.4).
	var step_bridge := JCPhysicsBridge.new()
	step_bridge.add_capsule_static_box({"center": [0.0, -0.5, 0.0],
		"half_extents": [10.0, 0.5, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0]})
	step_bridge.add_capsule_static_box({"center": [3.0, 0.0, 0.0],
		"half_extents": [1.0, 0.5, 2.0], "rotation": [0.0, 0.0, 0.0, 1.0]})
	step_bridge.create_capsule(0.35, 1.8)
	step_bridge.set_capsule_state(0, {"position": [0.0, 0.9, 0.0],
		"velocity": [0.0, 0.0, 0.0], "grounded": true})
	var saw_step := false
	var step_last: Dictionary = {}
	for i in range(60):
		step_last = step_bridge.capsule_step(0, {"direction": [1.0, 0.0, 0.0]})
		if not _check(str(step_last.get("disposition", "")) == "ok",
				"physics capsule step-up: step %d %s" % [i, step_last]):
			return false
		saw_step = saw_step or bool(step_last.get("stepped_up", false))
	if not _check(saw_step, "physics capsule: never stepped up"):
		return false
	var step_pos: Array = (step_last.get("state", {}) as Dictionary).get("position", [])
	if not _check(absf(step_pos[1] - 1.4) < 0.05,
			"physics capsule: step-up top y %s" % [step_pos]):
		return false

	# An unknown id is a structured error; capsule_state of an unknown id is
	# empty (inspection, not an error path).
	var bad_step: Dictionary = bridge.capsule_step(99, {"direction": [1.0, 0.0, 0.0]})
	if not _check(str(bad_step.get("disposition", "")) == "error"
			and not (bad_step.get("error", {}) as Dictionary).is_empty(),
			"physics capsule: unknown id %s" % [bad_step]):
		return false
	if not _check((bridge.capsule_state(99) as Dictionary).is_empty(),
			"physics capsule: unknown state not empty"):
		return false
	return true


func _test_physics_bridge_invalid() -> bool:
	var bridge := JCPhysicsBridge.new()
	# An unknown shape kind is a structured rejection, never a crash.
	var bad_shape: Dictionary = bridge.add_body({"shape": "banana", "motion": "dynamic"})
	if not _check(str(bad_shape.get("disposition", "")) == "error"
			and int(bad_shape.get("handle", 0)) == -1
			and not (bad_shape.get("error", {}) as Dictionary).is_empty(),
			"physics invalid: bad shape %s" % [bad_shape]):
		return false
	# A non-finite mass is rejected by the world (structured, no mutation).
	var nan_mass: Dictionary = bridge.add_body({
		"shape": "box", "motion": "dynamic",
		"box_half_extents": [0.5, 0.5, 0.5],
		"mass": NAN,
	})
	if not _check(str(nan_mass.get("disposition", "")) == "error"
			and int(nan_mass.get("handle", 0)) == -1,
			"physics invalid: NaN mass %s" % [nan_mass]):
		return false
	# A wrong-typed key is a structured rejection.
	var wrong_type: Dictionary = bridge.add_body({"position": "not an array"})
	if not _check(str(wrong_type.get("disposition", "")) == "error"
			and int(wrong_type.get("handle", 0)) == -1,
			"physics invalid: wrong type %s" % [wrong_type]):
		return false
	# Every rejection left the world empty.
	if not _check(bridge.body_count() == 0, "physics invalid: world not empty"):
		return false
	# Degenerate capsule dimensions are rejected; the list is unchanged.
	var bad_capsule: Dictionary = bridge.create_capsule(0.0, 1.8)
	if not _check(str(bad_capsule.get("disposition", "")) == "error"
			and int(bad_capsule.get("id", -1)) == -1,
			"physics invalid: zero radius %s" % [bad_capsule]):
		return false
	if not _check(bridge.capsule_count() == 0, "physics invalid: capsule list not empty"):
		return false
	return true


func _test_physics_bridge_populate() -> bool:
	var bridge := JCPhysicsBridge.new()
	var result: Dictionary = bridge.populate_from_pfx(_physics_pfx_bytes())
	if not _check(str(result.get("disposition", "")) == "ok",
			"physics populate: disposition %s" % [result.get("disposition")]):
		return false
	if not _check(int(result.get("bodies_planned", -1)) == 2,
			"physics populate: bodies_planned %s" % [result.get("bodies_planned")]):
		return false
	if not _check(int(result.get("bodies_created", -1)) == 1,
			"physics populate: bodies_created %s" % [result.get("bodies_created")]):
		return false
	var created: Array = result.get("created", [])
	if not _check(created.size() == 1, "physics populate: created size %s" % [created]):
		return false
	var first: Dictionary = created[0]
	if not _check(int(first.get("handle", -1)) == 0 and int(first.get("object", -1)) == 10,
			"physics populate: created entry %s" % [first]):
		return false
	var skipped: Array = result.get("skipped", [])
	if not _check(skipped.size() == 1, "physics populate: skipped size %s" % [skipped]):
		return false
	var skipped_entry: Dictionary = skipped[0]
	if not _check(int(skipped_entry.get("object", -1)) == 12
			and str(skipped_entry.get("reason", "")) != "",
			"physics populate: skipped entry %s" % [skipped_entry]):
		return false
	# The created body is a real world body: it falls under gravity.
	if not _check(bridge.body_count() == 1, "physics populate: world body_count"):
		return false
	for i in range(12):
		bridge.step()
	var t: Dictionary = bridge.get_transform(0)
	var pos: Array = t.get("position", [])
	if not _check(pos.size() == 3 and pos[1] < 2.25 and pos[1] > 2.0,
			"physics populate: created body fell %s" % [pos]):
		return false

	# Malformed bytes are a structured error; the world is untouched.
	var broken := JCPhysicsBridge.new()
	var bad: Dictionary = broken.populate_from_pfx(PackedByteArray([0x01, 0x02, 0x03]))
	if not _check(str(bad.get("disposition", "")) == "error"
			and not (bad.get("error", {}) as Dictionary).is_empty()
			and broken.body_count() == 0,
			"physics populate: malformed %s" % [bad]):
		return false
	return true


func _test_character_bridge() -> bool:
	var bridge := JCCharacterBridge.new()

	# SKL -> Skeleton3D: three bones with names, parents and translation-only
	# rest poses taken from the bind translations.
	var result: Dictionary = bridge.build_skeleton(_character_skl_bytes())
	if not _check(str(result.get("disposition", "")) == "ok",
			"character skeleton: disposition %s (%s)" % [
				result.get("disposition"), result.get("error", {})
			]):
		return false
	var skeleton: Skeleton3D = result.get("skeleton")
	if not _check(skeleton != null, "character skeleton: skeleton is null"):
		return false
	if not _check(int(result.get("bone_count", -1)) == 3,
			"character skeleton: bone_count %s" % [result.get("bone_count")]):
		return false
	if not _check(skeleton.get_bone_count() == 3,
			"character skeleton: get_bone_count %d" % [skeleton.get_bone_count()]):
		return false
	if not _check(str(skeleton.get_bone_name(0)) == "root_bone"
			and str(skeleton.get_bone_name(1)) == "child_a"
			and str(skeleton.get_bone_name(2)) == "child_b",
			"character skeleton: bone names %s/%s/%s" % [
				skeleton.get_bone_name(0), skeleton.get_bone_name(1), skeleton.get_bone_name(2)
			]):
		return false
	if not _check(skeleton.get_bone_parent(0) == -1
			and skeleton.get_bone_parent(1) == 0
			and skeleton.get_bone_parent(2) == 1,
			"character skeleton: bone parents %d/%d/%d" % [
				skeleton.get_bone_parent(0), skeleton.get_bone_parent(1), skeleton.get_bone_parent(2)
			]):
		return false
	if not _check(skeleton.get_bone_rest(0).origin == Vector3.ZERO
			and skeleton.get_bone_rest(1).origin == Vector3(1.0, 0.5, 0.25)
			and skeleton.get_bone_rest(2).origin == Vector3(-1.0, 0.75, 0.5),
			"character skeleton: rest origins %s/%s/%s" % [
				skeleton.get_bone_rest(0).origin, skeleton.get_bone_rest(1).origin,
				skeleton.get_bone_rest(2).origin
			]):
		return false
	if not _check(skeleton.get_bone_rest(1).basis == Basis.IDENTITY
			and skeleton.get_bone_rest(2).basis == Basis.IDENTITY,
			"character skeleton: rest basis not identity"):
		return false
	if not _check((result.get("error", {}) as Dictionary).is_empty(),
			"character skeleton: error not empty"):
		return false

	# Determinism: identical bytes build an identical structure.
	var again: Dictionary = bridge.build_skeleton(_character_skl_bytes())
	var again_skeleton: Skeleton3D = again.get("skeleton")
	if not _check(str(again.get("disposition", "")) == "ok"
			and again_skeleton != null
			and again_skeleton.get_bone_count() == 3
			and str(again_skeleton.get_bone_name(2)) == "child_b"
			and again_skeleton.get_bone_rest(1).origin == Vector3(1.0, 0.5, 0.25),
			"character skeleton: rebuild not deterministic: %s" % [again]):
		return false

	# ANIM -> Animation: two source tracks become three Animation tracks (one
	# rotation + one position track for "child_a", one rotation for "child_b").
	var anim_result: Dictionary = bridge.build_animation(_character_anim_bytes())
	if not _check(str(anim_result.get("disposition", "")) == "ok",
			"character animation: disposition %s (%s)" % [
				anim_result.get("disposition"), anim_result.get("error", {})
			]):
		return false
	var animation: Animation = anim_result.get("animation")
	if not _check(animation != null, "character animation: animation is null"):
		return false
	if not _check(int(anim_result.get("track_count", -1)) == 3,
			"character animation: track_count %s" % [anim_result.get("track_count")]):
		return false
	if not _check(animation.get_track_count() == 3,
			"character animation: get_track_count %d" % [animation.get_track_count()]):
		return false
	if not _check(is_equal_approx(float(anim_result.get("duration", 0.0)), 1.0)
			and is_equal_approx(float(animation.get_length()), 1.0),
			"character animation: duration %s / %s" % [
				anim_result.get("duration"), animation.get_length()
			]):
		return false
	if not _check(int(animation.track_get_type(0)) == Animation.TYPE_ROTATION_3D
			and str(animation.track_get_path(0)) == ":child_a",
			"character animation: track 0 %s %s" % [
				animation.track_get_type(0), animation.track_get_path(0)
			]):
		return false
	if not _check(int(animation.track_get_type(1)) == Animation.TYPE_POSITION_3D
			and str(animation.track_get_path(1)) == ":child_a",
			"character animation: track 1 %s %s" % [
				animation.track_get_type(1), animation.track_get_path(1)
			]):
		return false
	if not _check(int(animation.track_get_type(2)) == Animation.TYPE_ROTATION_3D
			and str(animation.track_get_path(2)) == ":child_b",
			"character animation: track 2 %s %s" % [
				animation.track_get_type(2), animation.track_get_path(2)
			]):
		return false
	if not _check(animation.track_get_key_count(0) == 2
			and animation.track_get_key_count(1) == 2
			and animation.track_get_key_count(2) == 1,
			"character animation: key counts %d/%d/%d" % [
				animation.track_get_key_count(0), animation.track_get_key_count(1),
				animation.track_get_key_count(2)
			]):
		return false
	if not _check(animation.track_get_key_time(0, 0) == 0.0
			and animation.track_get_key_time(0, 1) == 0.5
			and animation.track_get_key_time(1, 0) == 0.0
			and animation.track_get_key_time(1, 1) == 1.0
			and animation.track_get_key_time(2, 0) == 0.0,
			"character animation: key times"):
		return false
	if not _check((anim_result.get("error", {}) as Dictionary).is_empty(),
			"character animation: error not empty"):
		return false
	return true


func _test_character_bridge_invalid() -> bool:
	var bridge := JCCharacterBridge.new()

	# Malformed SKL bytes: structured error, null skeleton, never a crash.
	var bad_skl: Dictionary = bridge.build_skeleton(PackedByteArray([0x01, 0x02, 0x03]))
	if not _check(str(bad_skl.get("disposition", "")) == "error"
			and bad_skl.get("skeleton") == null
			and int(bad_skl.get("bone_count", -1)) == 0,
			"character invalid skeleton: %s" % [bad_skl]):
		return false
	var skl_error: Dictionary = bad_skl.get("error", {})
	if not _check(not skl_error.is_empty()
			and str(skl_error.get("code", "")) == "malformed"
			and str(skl_error.get("source", "")) == "SKL"
			and int(skl_error.get("offset", -1)) >= 0
			and str(skl_error.get("reason", "")) != ""
			and str(skl_error.get("formatted", "")) != "",
			"character invalid skeleton error: %s" % [skl_error]):
		return false

	# Malformed ANIM bytes: structured error, null animation.
	var bad_anim: Dictionary = bridge.build_animation(PackedByteArray([0xFF, 0xFE]))
	if not _check(str(bad_anim.get("disposition", "")) == "error"
			and bad_anim.get("animation") == null
			and int(bad_anim.get("track_count", -1)) == 0,
			"character invalid animation: %s" % [bad_anim]):
		return false
	var anim_error: Dictionary = bad_anim.get("error", {})
	if not _check(not anim_error.is_empty()
			and str(anim_error.get("code", "")) == "malformed"
			and str(anim_error.get("source", "")) == "ANIM"
			and str(anim_error.get("reason", "")) != "",
			"character invalid animation error: %s" % [anim_error]):
		return false

	# Empty bytes are also a structured error, never a crash.
	var empty: Dictionary = bridge.build_skeleton(PackedByteArray())
	if not _check(str(empty.get("disposition", "")) == "error"
			and not (empty.get("error", {}) as Dictionary).is_empty(),
			"character empty skeleton: %s" % [empty]):
		return false
	var empty_anim: Dictionary = bridge.build_animation(PackedByteArray())
	if not _check(str(empty_anim.get("disposition", "")) == "error"
			and not (empty_anim.get("error", {}) as Dictionary).is_empty(),
			"character empty animation: %s" % [empty_anim]):
		return false
	return true


# W3.1 + W3.2: the whole-character build (Skeleton3D + AnimationPlayer +
# skinned MeshInstance3D + Skin) and the deterministic playback passthroughs.
# Synthetic bytes only; the skinned RBM retargets the JCMeshBridge fixture's
# palette to the synthetic 3-bone SKL.
func _test_character_skinned() -> bool:
	var bridge := JCCharacterBridge.new()
	var clips: Array = [{"name": "clip", "bytes": _character_anim_bytes()}]
	var result: Dictionary = bridge.build_character(_character_skl_bytes(), clips,
			_skinned_character_rbm_bytes())
	if not _check(str(result.get("disposition", "")) == "ok",
			"character skinned: disposition %s (%s)" % [
				result.get("disposition"), result.get("error", {})
			]):
		return false
	var skeleton: Skeleton3D = result.get("skeleton")
	var player: AnimationPlayer = result.get("player")
	var mesh_instance: MeshInstance3D = result.get("skinned")
	var skin: Skin = result.get("skin")
	if not _check(skeleton != null and player != null and mesh_instance != null
			and skin != null, "character skinned: null node in %s" % [result.keys()]):
		return false
	if not _check((result.get("error", {}) as Dictionary).is_empty(),
			"character skinned: error not empty"):
		return false

	# Structure: the player and the skinned mesh are children of the
	# skeleton (freeing it frees them); the mesh is bound to the skeleton
	# through the NodePath and carries the jc_skinning Skin.
	if not _check(player.get_parent() == skeleton
			and mesh_instance.get_parent() == skeleton,
			"character skinned: node ownership"):
		return false
	if not _check(mesh_instance.get_skeleton_path() == NodePath(".."),
			"character skinned: skeleton NodePath %s" % [mesh_instance.get_skeleton_path()]):
		return false
	if not _check(mesh_instance.get_skin() == skin
			and skin.get_bind_count() == 3,
			"character skinned: skin bind count %d" % [skin.get_bind_count()]):
		return false
	if not _check(str(skin.get_bind_name(0)) == "root_bone"
			and str(skin.get_bind_name(1)) == "child_a"
			and str(skin.get_bind_name(2)) == "child_b",
			"character skinned: skin bind names %s/%s/%s" % [
				skin.get_bind_name(0), skin.get_bind_name(1), skin.get_bind_name(2)
			]):
		return false
	if not _check(skin.get_bind_pose(0).origin == Vector3.ZERO
			and skin.get_bind_pose(1).origin == Vector3(-1.0, -0.5, -0.25),
			"character skinned: bind poses %s/%s" % [
				skin.get_bind_pose(0).origin, skin.get_bind_pose(1).origin
			]):
		return false
	if not _check(mesh_instance.mesh != null
			and mesh_instance.mesh.get_surface_count() == 1
			and mesh_instance.mesh.surface_get_array_len(0) == 4,
			"character skinned: mesh surface"):
		return false
	# Skin arrays: the palette-mapped bone index (2) in slot 2, weights
	# normalized (slot 2 carries 1.0).
	var arrays: Array = mesh_instance.mesh.surface_get_arrays(0)
	var bones: PackedInt32Array = arrays[Mesh.ARRAY_BONES]
	var weights: PackedFloat32Array = arrays[Mesh.ARRAY_WEIGHTS]
	if not _check(bones.size() == 16 and bones[2] == 2
			and weights.size() == 16 and is_equal_approx(weights[2], 1.0),
			"character skinned: skin arrays %s/%s" % [bones.slice(0, 4), weights.slice(0, 4)]):
		return false

	# The playback contract: MANUAL processing, speed scale 1.0 (the fixed
	# simulation delta drives advance(); no wall clock).
	if not _check(int(player.get_callback_mode_process())
			== AnimationMixer.ANIMATION_CALLBACK_MODE_PROCESS_MANUAL
			and is_equal_approx(player.get_speed_scale(), 1.0),
			"character skinned: playback contract mode %d speed %f" % [
				player.get_callback_mode_process(), player.get_speed_scale()
			]):
		return false

	# The report: provenance labels, counts and hashes.
	var report: Dictionary = result.get("report", {})
	if not _check(int(report.get("bone_count", -1)) == 3
			and int(report.get("clip_count", -1)) == 1
			and str(report.get("skinned_disposition", "")) == "built"
			and int(report.get("surface_count", -1)) == 1
			and int(report.get("skinned_vertex_count", -1)) == 4
			and int(report.get("skin_bind_count", -1)) == 3
			and bool(report.get("remapped", true)) == false,
			"character skinned: report counts %s" % [report]):
		return false
	var prov: Dictionary = report.get("provenance", {})
	if not _check(str(prov.get("skin_stream", "")) == "decoded"
			and str(prov.get("skinning_formulas", "")) == "decoded"
			and str(prov.get("skin_bind_poses", "")) == "decoded"
			and str(prov.get("godot_mapping", "")) == "native"
			and str(prov.get("playback_wiring", "")) == "native",
			"character skinned: provenance %s" % [prov]):
		return false
	if not _check(int(report.get("pose_hash", 0)) != 0
			and int(report.get("mesh_hash", 0)) != 0,
			"character skinned: hashes zero"):
		return false
	var pose_hash := int(report.get("pose_hash", 0))
	var mesh_hash := int(report.get("mesh_hash", 0))

	# Determinism: identical bytes build identical hashes. The rebuild
	# retargets the bridge's playback cache to the new player; the first
	# skeleton (with its player) is freed afterwards — the cache resolves
	# through the live ObjectID, so freeing a dead character never dangles.
	var again: Dictionary = bridge.build_character(_character_skl_bytes(), clips,
			_skinned_character_rbm_bytes())
	var again_report: Dictionary = again.get("report", {})
	if not _check(str(again.get("disposition", "")) == "ok"
			and int(again_report.get("pose_hash", 0)) == pose_hash
			and int(again_report.get("mesh_hash", 0)) == mesh_hash,
			"character skinned: rebuild hashes %s vs %s" % [again_report, report]):
		return false
	var stale_skeleton: Skeleton3D = result.get("skeleton")
	if stale_skeleton != null:
		stale_skeleton.free()
	# The cache retargeted to the rebuild's player: play works on the live
	# character and freeing the stale skeleton never dangles.
	if not _check(str(bridge.play("clip").get("disposition", "")) == "ok",
			"character skinned: play after freeing the stale skeleton"):
		return false
	var live_skeleton: Skeleton3D = again.get("skeleton")
	if not _check(live_skeleton != null, "character skinned: rebuild skeleton null"):
		return false

	# Deterministic playback: two advances of the same fixed delta land at
	# the same position; a fresh bridge replaying the same deltas agrees.
	if not _check(str(bridge.play("clip").get("disposition", "")) == "ok",
			"character skinned: play"):
		return false
	if not _check(is_equal_approx(float(bridge.playback_position().get("position", -1.0)), 0.0),
			"character skinned: initial position %s" % [bridge.playback_position()]):
		return false
	var fixed_delta := 1.0 / 120.0
	if not _check(str(bridge.advance(fixed_delta).get("disposition", "")) == "ok"
			and is_equal_approx(float(bridge.playback_position().get("position", -1.0)),
					fixed_delta),
			"character skinned: first advance %s" % [bridge.playback_position()]):
		return false
	if not _check(str(bridge.advance(fixed_delta).get("disposition", "")) == "ok"
			and is_equal_approx(float(bridge.playback_position().get("position", -1.0)),
					2.0 * fixed_delta),
			"character skinned: second advance %s" % [bridge.playback_position()]):
		return false
	var replay := JCCharacterBridge.new()
	replay.build_character(_character_skl_bytes(), clips, _skinned_character_rbm_bytes())
	replay.play("clip")
	replay.advance(fixed_delta)
	replay.advance(fixed_delta)
	if not _check(is_equal_approx(float(replay.playback_position().get("position", -1.0)),
			float(bridge.playback_position().get("position", -1.0))),
			"character skinned: replay position %s vs %s" % [
				replay.playback_position(), bridge.playback_position()
			]):
		return false

	# The cursor seam: seek(t) sets the playback position immediately and
	# applies the pose (child_a's t=0.5 keys are exact: the normalized
	# quaternion (0, 1, 0, 0) and the translation lerp midpoint
	# (0, 0.625, 0.3125) from the f16 keys 0.125 -> 0.5).
	if not _check(str(bridge.seek(0.5).get("disposition", "")) == "ok"
			and is_equal_approx(float(bridge.playback_position().get("position", -1.0)), 0.5),
			"character skinned: seek position %s" % [bridge.playback_position()]):
		return false
	var pose_rotation: Quaternion = live_skeleton.get_bone_pose_rotation(1)
	var pose_position: Vector3 = live_skeleton.get_bone_pose_position(1)
	if not _check(pose_rotation.is_equal_approx(Quaternion(0.0, 1.0, 0.0, 0.0))
			and pose_position.is_equal_approx(Vector3(0.0, 0.625, 0.3125)),
			"character skinned: seek pose %s/%s" % [pose_rotation, pose_position]):
		return false
	if not _check(str(bridge.seek(0.0).get("disposition", "")) == "ok"
			and is_equal_approx(float(bridge.playback_position().get("position", -1.0)), 0.0),
			"character skinned: seek back"):
		return false

	# Root motion: the fixture clip has no "root_bone" track, so the sample
	# is a structured present=false with the zero translation (never an
	# error); an unknown clip name is a structured error.
	var root: Dictionary = bridge.root_motion("clip", 0.0)
	if not _check(str(root.get("disposition", "")) == "ok"
			and bool(root.get("present", true)) == false
			and root.get("translation") == Vector3.ZERO,
			"character skinned: root motion %s" % [root]):
		return false
	if not _check(not (bridge.root_motion("missing", 0.0).get("error", {}) as Dictionary).is_empty(),
			"character skinned: root motion unknown clip"):
		return false

	# Error paths: unknown clip, negative delta, no character built — all
	# structured, never a crash.
	if not _check(not (bridge.play("missing").get("error", {}) as Dictionary).is_empty(),
			"character skinned: play unknown clip"):
		return false
	if not _check(not (bridge.advance(-1.0).get("error", {}) as Dictionary).is_empty(),
			"character skinned: negative delta"):
		return false
	var fresh := JCCharacterBridge.new()
	if not _check(not (fresh.play("clip").get("error", {}) as Dictionary).is_empty()
			and not (fresh.advance(fixed_delta).get("error", {}) as Dictionary).is_empty()
			and not (fresh.playback_position().get("error", {}) as Dictionary).is_empty(),
			"character skinned: playback before build"):
		return false

	# Freeing the live character kills the playback target: a structured
	# error, never a crash or a dangling call.
	if live_skeleton != null:
		live_skeleton.free()
	if not _check(not (bridge.play("clip").get("error", {}) as Dictionary).is_empty()
			and not (bridge.advance(fixed_delta).get("error", {}) as Dictionary).is_empty()
			and not (bridge.playback_position().get("error", {}) as Dictionary).is_empty(),
			"character skinned: playback on freed character"):
		return false

	# Structured skip: an empty RBM payload builds the skeleton and player
	# without a skinned mesh (skinned null, report says skipped). This
	# rebuild retargets the cache again; both skeletons free cleanly.
	var skip_result: Dictionary = bridge.build_character(_character_skl_bytes(), clips,
			PackedByteArray())
	var skip_report: Dictionary = skip_result.get("report", {})
	if not _check(str(skip_result.get("disposition", "")) == "ok"
			and skip_result.get("skinned") == null
			and skip_result.get("skin") == null
			and skip_result.get("player") != null
			and str(skip_report.get("skinned_disposition", "")) == "skipped"
			and str(skip_report.get("skipped_reason", "")) != "",
			"character skinned: skip path %s" % [skip_result.get("disposition")]):
		return false
	var skip_skeleton: Skeleton3D = skip_result.get("skeleton")
	if skip_skeleton != null:
		skip_skeleton.free()
	return true


# --- W3.4: character-on-rig + weapon socket + cursor drive (synthetic) -------
func _test_character_on_rig() -> bool:
	# The W3.4 node-structure check: the character rides under a rig Node3D,
	# a BoneAttachment3D weapon socket binds a named rig bone and the cursor
	# drive (play + advance + seek per synthetic cursor) is deterministic —
	# the game_root contract, exercised at the bridge level (the smoke dir
	# carries no scripts/). Synthetic bytes only.
	var rig := Node3D.new()
	rig.name = "PlayerRig"
	var bridge := JCCharacterBridge.new()
	var clips: Array = [{"name": "mhstd", "bytes": _character_anim_bytes()}]
	var built: Dictionary = bridge.build_character(_character_skl_bytes(), clips,
			_skinned_character_rbm_bytes())
	if not _check(str(built.get("disposition", "")) == "ok",
			"character on rig: build %s" % [built]):
		return false
	var skeleton: Skeleton3D = built.get("skeleton")
	if not _check(skeleton != null, "character on rig: skeleton"):
		return false
	rig.add_child(skeleton)
	if not _check(rig.get_node_or_null(^"PlayerCharacter") == null
			and skeleton.get_parent() == rig, "character on rig: skeleton rides under the rig"):
		return false

	# The weapon-attach socket (W3.4 seam): a BoneAttachment3D bound to a
	# named rig bone (the synthetic rig's tracked bone; the shipped rigs bind
	# attach_right — see game_root._weapon_socket_bone).
	var socket := BoneAttachment3D.new()
	socket.name = "WeaponSocket"
	skeleton.add_child(socket)
	socket.bone_name = "child_a"
	if not _check(socket.get_bone_name() == "child_a"
			and skeleton.find_bone(socket.get_bone_name()) >= 0,
			"character on rig: weapon socket binds a rig bone"):
		return false

	# The cursor drive: two identical cursor streams end at identical
	# playback positions (the game_root apply_anim_cursor contract).
	var positions: Array[float] = []
	for run: int in range(2):
		for step: int in range(6):
			if step == 0:
				if not _check(str(bridge.play("mhstd").get("disposition", "")) == "ok",
						"character on rig: cursor play (run %d)" % run):
					return false
			if not _check(str(bridge.advance(1.0 / 120.0).get("disposition", "")) == "ok"
					and str(bridge.seek(0.05 * step).get("disposition", "")) == "ok",
					"character on rig: cursor tick (run %d step %d)" % [run, step]):
				return false
		positions.append(float(bridge.playback_position().get("position", -1.0)))
	if not _check(positions.size() == 2 and absf(positions[0] - positions[1]) < 0.0000001,
			"character on rig: cursor drive deterministic %s" % [positions]):
		return false

	rig.free() # frees the skeleton + its player/socket children
	return true


# --- actor bridge (synthetic RBMDL + transform only; no original assets) -----
func _test_actor_bridge() -> bool:
	var bridge := JCActorBridge.new()

	# Spawn: node is a MeshInstance3D carrying the mesh bridge's cube mesh,
	# placed at the requested position with the requested yaw.
	var transform := {"position": [1.0, 2.0, 3.0], "yaw": 90.0}
	var spawned: Dictionary = bridge.spawn_actor(_cube_bytes(false), transform,
			"ActorSmoke", "crate")
	if not _check(str(spawned.get("disposition", "")) == "ok",
			"actor spawn: disposition %s (%s)" % [
				spawned.get("disposition"), spawned.get("error", {})
			]):
		return false
	if not _check((spawned.get("error", {}) as Dictionary).is_empty(),
			"actor spawn: error not empty"):
		return false
	var handle := int(spawned.get("handle", 0))
	if not _check(handle >= 1, "actor spawn: handle %s" % [handle]):
		return false
	var node: Variant = spawned.get("node")
	if not _check(node != null and node is MeshInstance3D, "actor spawn: node"):
		return false
	if not _check(str(node.name) == "ActorSmoke", "actor spawn: name %s" % [node.name]):
		return false
	if not _check(int(node.get_meta("actor_handle")) == handle
			and str(node.get_meta("actor_kind")) == "crate"
			and str(node.get_meta("material_provenance")) == "native"
			and str(node.get_meta("provenance")) == "decoded",
			"actor spawn: meta %s" % [node.get_meta("actor_handle")]):
		return false

	# Mesh reuse: the cube entry's single surface carries through unchanged.
	var mesh: Variant = node.mesh
	if not _check(mesh != null and mesh is ArrayMesh
			and mesh.get_surface_count() == 1,
			"actor spawn: mesh %s" % [mesh]):
		return false
	if not _check(mesh.surface_get_array_len(0) == 8
			and mesh.surface_get_array_index_len(0) == 36,
			"actor spawn: mesh counts"):
		return false

	# Transform round-trip: position exact, yaw a +90 degree rotation about Y
	# (right-handed: +X maps to -Z, +Z maps to +X, +Y is fixed).
	var node_transform: Transform3D = node.transform
	if not _check(node_transform.origin == Vector3(1.0, 2.0, 3.0),
			"actor spawn: origin %s" % [node_transform.origin]):
		return false
	var basis: Basis = node_transform.basis
	if not _check((basis * Vector3(1, 0, 0)).is_equal_approx(Vector3(0, 0, -1))
			and (basis * Vector3(0, 0, 1)).is_equal_approx(Vector3(1, 0, 0))
			and (basis * Vector3(0, 1, 0)).is_equal_approx(Vector3(0, 1, 0)),
			"actor spawn: yaw basis %s" % [basis]):
		return false

	# actor_count tracks live actors.
	if not _check(int(bridge.actor_count()) == 1, "actor spawn: count %d" % [bridge.actor_count()]):
		return false

	# get_actor round-trip from the stored record.
	var info: Dictionary = bridge.get_actor(handle)
	if not _check(str(info.get("disposition", "")) == "ok"
			and str(info.get("name", "")) == "ActorSmoke"
			and str(info.get("kind", "")) == "crate",
			"actor get: info %s" % [info]):
		return false
	var info_transform: Dictionary = info.get("transform", {})
	if not _check(info_transform.get("position") == [1.0, 2.0, 3.0]
			and is_equal_approx(float(info_transform.get("yaw", -1.0)), 90.0),
			"actor get: transform %s" % [info_transform]):
		return false
	if not _check((info.get("error", {}) as Dictionary).is_empty(),
			"actor get: error not empty"):
		return false

	# Unknown handles: structured errors, never a crash.
	var unknown_despawn: Dictionary = bridge.despawn_actor(9999)
	if not _check(str(unknown_despawn.get("disposition", "")) == "error",
			"actor despawn unknown: %s" % [unknown_despawn]):
		return false
	var unknown_error: Dictionary = unknown_despawn.get("error", {})
	if not _check(str(unknown_error.get("code", "")) == "invalid_argument"
			and str(unknown_error.get("reason", "")) != "",
			"actor despawn unknown error: %s" % [unknown_error]):
		return false
	var unknown_get: Dictionary = bridge.get_actor(9999)
	if not _check(str(unknown_get.get("disposition", "")) == "error"
			and not (unknown_get.get("error", {}) as Dictionary).is_empty(),
			"actor get unknown: %s" % [unknown_get]):
		return false
	var zero_get: Dictionary = bridge.get_actor(0)
	if not _check(str(zero_get.get("disposition", "")) == "error",
			"actor get zero: %s" % [zero_get]):
		return false

	# Despawn: the node is freed synchronously and the handle is dropped.
	var despawned: Dictionary = bridge.despawn_actor(handle)
	if not _check(str(despawned.get("disposition", "")) == "ok"
			and (despawned.get("error", {}) as Dictionary).is_empty(),
			"actor despawn: %s" % [despawned]):
		return false
	if not _check(not is_instance_valid(node), "actor despawn: node still valid"):
		return false
	if not _check(int(bridge.actor_count()) == 0,
			"actor despawn: count %d" % [bridge.actor_count()]):
		return false

	# Despawning the same handle twice is a structured error, not a crash.
	var double_despawn: Dictionary = bridge.despawn_actor(handle)
	if not _check(str(double_despawn.get("disposition", "")) == "error"
			and not (double_despawn.get("error", {}) as Dictionary).is_empty(),
			"actor double despawn: %s" % [double_despawn]):
		return false

	# Parented spawn: the node joins the parent; despawn removes and frees it.
	var parented: Dictionary = bridge.spawn_actor(_cube_bytes(false),
			{"position": [0.0, 0.0, 0.0]}, "ActorParented", "prop", root)
	if not _check(str(parented.get("disposition", "")) == "ok",
			"actor parented spawn: %s" % [parented.get("error", {})]):
		return false
	var parented_node: Variant = parented.get("node")
	if not _check(parented_node != null
			and parented_node.get_parent() == root,
			"actor parented spawn: parent %s" % [parented_node]):
		return false
	# Default yaw: no rotation (identity basis).
	if not _check(parented_node.transform.basis.x.is_equal_approx(Vector3(1, 0, 0))
			and parented_node.transform.basis.y.is_equal_approx(Vector3(0, 1, 0))
			and parented_node.transform.basis.z.is_equal_approx(Vector3(0, 0, 1)),
			"actor parented spawn: default yaw basis"):
		return false
	var parented_despawn: Dictionary = bridge.despawn_actor(int(parented.get("handle", 0)))
	if not _check(str(parented_despawn.get("disposition", "")) == "ok"
			and not is_instance_valid(parented_node)
			and int(bridge.actor_count()) == 0,
			"actor parented despawn: %s" % [parented_despawn]):
		return false

	# Malformed bytes: structured error passed through from the mesh bridge,
	# null node, handle 0, never a crash.
	var empty_spawn: Dictionary = bridge.spawn_actor(PackedByteArray(),
			{"position": [0.0, 0.0, 0.0]}, "ActorEmpty", "prop")
	if not _check(str(empty_spawn.get("disposition", "")) == "error"
			and empty_spawn.get("node") == null
			and int(empty_spawn.get("handle", -1)) == 0,
			"actor empty spawn: %s" % [empty_spawn]):
		return false
	var empty_error: Dictionary = empty_spawn.get("error", {})
	if not _check(str(empty_error.get("code", "")) == "malformed"
			and int(empty_error.get("offset", -1)) >= 0
			and str(empty_error.get("reason", "")) != ""
			and str(empty_error.get("formatted", "")) != "",
			"actor empty spawn error: %s" % [empty_error]):
		return false
	var garbage_spawn: Dictionary = bridge.spawn_actor(
			("garbage".repeat(10)).to_utf8_buffer(),
			{"position": [0.0, 0.0, 0.0]}, "ActorGarbage", "prop")
	if not _check(str(garbage_spawn.get("disposition", "")) == "error"
			and garbage_spawn.get("node") == null,
			"actor garbage spawn: %s" % [garbage_spawn]):
		return false

	# Parsed but empty entry (open sheet, no built surface): unsupported.
	var sheet_spawn: Dictionary = bridge.spawn_actor(_open_sheet_bytes(),
			{"position": [0.0, 0.0, 0.0]}, "ActorSheet", "prop")
	if not _check(str(sheet_spawn.get("disposition", "")) == "error"
			and sheet_spawn.get("node") == null
			and str((sheet_spawn.get("error", {}) as Dictionary).get("code", ""))
					== "unsupported",
			"actor open sheet spawn: %s" % [sheet_spawn]):
		return false

	# Bad transforms: structured invalid_argument errors.
	var missing_position: Dictionary = bridge.spawn_actor(_cube_bytes(false),
			{"yaw": 10.0}, "ActorNoPos", "prop")
	if not _check(str(missing_position.get("disposition", "")) == "error"
			and str((missing_position.get("error", {}) as Dictionary).get("code", ""))
					== "invalid_argument",
			"actor missing position: %s" % [missing_position]):
		return false
	var nan_spawn: Dictionary = bridge.spawn_actor(_cube_bytes(false),
			{"position": [NAN, 0.0, 0.0]}, "ActorNaN", "prop")
	if not _check(str(nan_spawn.get("disposition", "")) == "error"
			and str((nan_spawn.get("error", {}) as Dictionary).get("code", ""))
					== "invalid_argument",
			"actor NaN position: %s" % [nan_spawn]):
		return false
	var bad_yaw: Dictionary = bridge.spawn_actor(_cube_bytes(false),
			{"position": [0.0, 0.0, 0.0], "yaw": "east"}, "ActorBadYaw", "prop")
	if not _check(str(bad_yaw.get("disposition", "")) == "error"
			and str((bad_yaw.get("error", {}) as Dictionary).get("code", ""))
					== "invalid_argument",
			"actor bad yaw: %s" % [bad_yaw]):
		return false

	# Empty actor name: structured error.
	var no_name: Dictionary = bridge.spawn_actor(_cube_bytes(false),
			{"position": [0.0, 0.0, 0.0]}, "", "prop")
	if not _check(str(no_name.get("disposition", "")) == "error"
			and no_name.get("node") == null,
			"actor empty name: %s" % [no_name]):
		return false

	# Errors never allocate handles.
	if not _check(int(bridge.actor_count()) == 0,
			"actor errors: count %d" % [bridge.actor_count()]):
		return false

	# Determinism: identical inputs build an identically structured node;
	# handles stay monotonic and are never reused.
	var first: Dictionary = bridge.spawn_actor(_cube_bytes(false), transform,
			"ActorTwice", "crate")
	var second: Dictionary = bridge.spawn_actor(_cube_bytes(false), transform,
			"ActorTwice", "crate")
	if not _check(str(first.get("disposition", "")) == "ok"
			and str(second.get("disposition", "")) == "ok"
			and int(second.get("handle", 0)) > int(first.get("handle", 0)),
			"actor determinism: handles %s/%s" % [
				first.get("handle"), second.get("handle")
			]):
		return false
	var first_node: Variant = first.get("node")
	var second_node: Variant = second.get("node")
	if not _check(str(first_node.name) == str(second_node.name)
			and first_node.transform.origin == second_node.transform.origin
			and first_node.mesh.get_surface_count()
					== second_node.mesh.get_surface_count()
			and first_node.mesh.surface_get_array_len(0)
					== second_node.mesh.surface_get_array_len(0),
			"actor determinism: structure %s/%s" % [first_node, second_node]):
		return false
	if not _check(int(bridge.actor_count()) == 2,
			"actor determinism: count %d" % [bridge.actor_count()]):
		return false
	bridge.despawn_actor(int(first.get("handle", 0)))
	bridge.despawn_actor(int(second.get("handle", 0)))
	if not _check(int(bridge.actor_count()) == 0,
			"actor determinism cleanup: count %d" % [bridge.actor_count()]):
		return false
	return true


## JCSpawnBridge (docs/next-steps.md step 1, the deferred Godot wiring named
## in src/runtime/spawn_realizer.hpp): registration + the script-facing
## surface. realize_spawn/realize_report take pure C++ JCSpawnResult/
## JCSpawnReport types (not Variants), so GDScript cannot drive them; this
## check guards the ClassDB registration, instantiation and the bound
## passthrough to the owned actor bridge. The JCSpawnResult -> node mapping
## is unit-tested (tests/cpp/test_spawn_bridge.cpp) and node creation itself
## is covered headlessly by _test_actor_bridge above.
func _test_spawn_bridge() -> bool:
	if not _check(ClassDB.class_exists("JCSpawnBridge"),
			"spawn bridge: class not registered"):
		return false
	var bridge := JCSpawnBridge.new()
	if not _check(bridge != null, "spawn bridge: instantiate"):
		return false
	# The owned actor bridge starts empty.
	if not _check(int(bridge.actor_count()) == 0,
			"spawn bridge: actor_count %d" % [bridge.actor_count()]):
		return false
	# Unknown handles through the owned actor bridge: structured errors,
	# never a crash.
	var unknown_despawn: Dictionary = bridge.despawn_actor(9999)
	if not _check(str(unknown_despawn.get("disposition", "")) == "error"
			and str((unknown_despawn.get("error", {}) as Dictionary).get("code", ""))
					== "invalid_argument",
			"spawn bridge despawn unknown: %s" % [unknown_despawn]):
		return false
	var zero_despawn: Dictionary = bridge.despawn_actor(0)
	if not _check(str(zero_despawn.get("disposition", "")) == "error",
			"spawn bridge despawn zero: %s" % [zero_despawn]):
		return false
	# No actor was created by the error paths.
	if not _check(int(bridge.actor_count()) == 0,
			"spawn bridge: count after errors %d" % [bridge.actor_count()]):
		return false
	return true


func _test_game_bridge() -> bool:
	# Game bridge (playability plan W0.2/W0.4/W0.5): boot, flow gating,
	# mission start, quantized stepping, snapshot/hash, menu actions, the
	# not-wired save-slot surface and the replay pack/unpack. Synthetic
	# fixtures only — no JC_GAME_ROOT, no corpus, no wall clock.
	if not _check(ClassDB.class_exists("JCGameBridge"),
			"game bridge: class not registered"):
		return false
	var bridge := JCGameBridge.new()
	if not _check(bridge != null, "game bridge: instantiate"):
		return false
	# Boot without an install root: ok, flow "boot", never a crash.
	var boot_result: Dictionary = bridge.boot("")
	if not _check(str(boot_result.get("disposition", "")) == "ok",
			"game bridge boot: %s" % [boot_result]):
		return false
	if not _check(str(boot_result.get("flow", "")) == "boot",
			"game bridge boot flow: %s" % [boot_result.get("flow", "")]):
		return false
	if not _check(bridge.booted(), "game bridge booted flag"):
		return false
	# A second boot is rejected (nothing resets underneath).
	var second_boot: Dictionary = bridge.boot("")
	if not _check(str(second_boot.get("disposition", "")) == "error",
			"game bridge second boot: %s" % [second_boot]):
		return false
	# Steps before the Playing state are structured rejections (W0.6 gating).
	var boot_step: Dictionary = bridge.step_input({})
	if not _check(str(boot_step.get("disposition", "")) == "error",
			"game bridge boot-state step: %s" % [boot_step]):
		return false
	# The flow reaches Playing without any mission through menu actions;
	# stepping is then safe (session test-9 semantics).
	if not _check(str(bridge.menu_action("boot_complete").get("flow", "")) == "front_end",
			"game bridge boot_complete"):
		return false
	if not _check(str(bridge.menu_action("start_loading").get("flow", "")) == "loading",
			"game bridge start_loading"):
		return false
	if not _check(str(bridge.step_input({}).get("disposition", "")) == "error",
			"game bridge loading-state step"):
		return false
	if not _check(str(bridge.menu_action("loading_complete").get("flow", "")) == "playing",
			"game bridge loading_complete"):
		return false
	var last_snapshot: Dictionary = {}
	for _index: int in range(10):
		var stepped: Dictionary = bridge.step_input({})
		if not _check(str(stepped.get("disposition", "")) == "ok",
				"game bridge playing step: %s" % [stepped]):
			return false
		last_snapshot = stepped.get("snapshot", {})
	if not _check(int(last_snapshot.get("tick", 0)) == 10,
			"game bridge snapshot tick: %s" % [last_snapshot.get("tick", -1)]):
		return false
	if not _check(int(last_snapshot.get("state_hash", 0)) != 0,
			"game bridge snapshot hash is nonzero"):
		return false
	if not _check(int(bridge.state_hash()) == int(last_snapshot.get("state_hash", 0)),
			"game bridge state_hash matches the snapshot"):
		return false
	if not _check(bool(last_snapshot.get("mission_active", true)) == false,
			"game bridge snapshot reports no mission"):
		return false
	# Snapshot shape before/after steps: all documented fields present.
	var snap: Dictionary = bridge.snapshot()
	for key: String in ["tick", "flow", "substates", "player", "mission_active",
			"mission_state_hash", "objectives_active", "objectives_satisfied",
			"current_objective_key", "actors", "chunk_live", "checkpoints_served",
			"state_hash"]:
		if not _check(snap.has(key), "game bridge snapshot field %s" % key):
			return false
	# Menu actions: unknown names and invalid transitions are rejections;
	# the full round trip Complete -> FrontEnd works.
	if not _check(str(bridge.menu_action("jump").get("disposition", "")) == "error",
			"game bridge unknown menu action"):
		return false
	if not _check(str(bridge.menu_action("mission_complete").get("flow", "")) == "complete",
			"game bridge mission_complete"):
		return false
	if not _check(str(bridge.menu_action("to_front_end").get("flow", "")) == "front_end",
			"game bridge to_front_end"):
		return false
	# Save slots (W11.6): a named error until the caller supplies the user://
	# home, then a real save/list/load/delete round trip.
	var unconfigured: Dictionary = bridge.list_slots()
	if not _check(str(unconfigured.get("disposition", "")) == "error"
			and str((unconfigured.get("error", {}) as Dictionary).get("reason", ""))
					== "list_slots: save_directory_not_configured",
			"game bridge list_slots needs a directory: %s" % unconfigured):
		return false
	var slot_dir: String = OS.get_temp_dir().path_join("just_godot_smoke_slots")
	if not _check(str(bridge.configure_save_directory(slot_dir).get("disposition", "")) == "ok",
			"game bridge configure_save_directory"):
		return false
	var saved: Dictionary = bridge.save_slot(0, "smoke")
	if not _check(str(saved.get("disposition", "")) == "ok",
			"game bridge save_slot: %s" % saved):
		return false
	var listing: Dictionary = bridge.list_slots()
	if not _check(str(listing.get("disposition", "")) == "ok"
			and (listing.get("slots", []) as Array).size() == 1,
			"game bridge list_slots: %s" % listing):
		return false
	var loaded: Dictionary = bridge.load_slot(0)
	if not _check(str(loaded.get("disposition", "")) == "ok",
			"game bridge load_slot: %s" % loaded):
		return false
	var deleted: Dictionary = bridge.delete_slot(0)
	if not _check(str(deleted.get("disposition", "")) == "ok"
			and bool(deleted.get("removed", false)),
			"game bridge delete_slot: %s" % deleted):
		return false
	# The slot file is gone; the directory is caller-owned and may remain.
	var missing: Dictionary = bridge.load_slot(0)
	if not _check(str((missing.get("error", {}) as Dictionary).get("reason", ""))
			== "slot_not_found",
			"game bridge load_slot after delete: %s" % missing):
		return false
	return _test_game_bridge_missions()


func _test_game_bridge_missions() -> bool:
	# Mission start paths on a fresh bridge: unknown id (structured miss),
	# registration (empty/duplicate/malformed rejections), the by-id start and
	# the bytes path, then a mission-active step.
	var bridge := JCGameBridge.new()
	if not _check(bridge != null, "game bridge missions: instantiate"):
		return false
	bridge.boot("")
	var miss: Dictionary = bridge.start_mission("no_such_mission")
	if not _check(str(miss.get("disposition", "")) == "error"
			and str((miss.get("error", {}) as Dictionary).get("code", "")) == "out_of_range",
			"game bridge unknown mission id: %s" % [miss]):
		return false
	if not _check(str(bridge.register_mission("", _mission_bytes()).get("disposition", ""))
			== "error",
			"game bridge empty mission id"):
		return false
	if not _check(str(bridge.register_mission("bad", PackedByteArray([0xFF, 0x00, 0x01]))
			.get("disposition", "")) == "error",
			"game bridge malformed mission payload"):
		return false
	if not _check(str(bridge.register_mission("smoke", _mission_bytes()).get("disposition", ""))
			== "ok",
			"game bridge register smoke mission"):
		return false
	if not _check(str(bridge.register_mission("smoke", _mission_bytes()).get("disposition", ""))
			== "error",
			"game bridge duplicate mission id"):
		return false
	# Start before FrontEnd is rejected (flow gating).
	if not _check(str(bridge.start_mission("smoke").get("disposition", "")) == "error",
			"game bridge start outside front_end"):
		return false
	bridge.menu_action("boot_complete")
	var started: Dictionary = bridge.start_mission("smoke")
	if not _check(str(started.get("disposition", "")) == "ok"
			and str(started.get("flow", "")) == "loading",
			"game bridge start_mission: %s" % [started]):
		return false
	bridge.menu_action("loading_complete")
	var stepped: Dictionary = bridge.step_input({"move_x": 1.0, "action_bits": 2})
	if not _check(str(stepped.get("disposition", "")) == "ok",
			"game bridge mission step: %s" % [stepped]):
		return false
	var snap: Dictionary = stepped.get("snapshot", {})
	if not _check(bool(snap.get("mission_active", false)) == true,
			"game bridge mission active after start"):
		return false
	# Objective rows appear only when the VM processes an add token
	# (mission_runtime apply_objective); at mission start the count is zero.
	if not _check(int(snap.get("objectives_active", -1)) == 0,
			"game bridge objectives before any add token: %s" % [snap.get("objectives_active", -1)]):
		return false
	# The bytes path parses and starts on its own bridge.
	var bytes_bridge := JCGameBridge.new()
	bytes_bridge.boot("")
	bytes_bridge.menu_action("boot_complete")
	var from_bytes: Dictionary = bytes_bridge.start_mission_bytes(_mission_bytes())
	if not _check(str(from_bytes.get("disposition", "")) == "ok"
			and str(from_bytes.get("flow", "")) == "loading",
			"game bridge start_mission_bytes: %s" % [from_bytes]):
		return false
	# Replay pack/unpack: 8-byte frames round-trip and step.
	var packed: PackedByteArray = JCGameBridge.pack_input_frame(1.0, -1.0, 0.5, 0.0, 5)
	if not _check(packed.size() == 8, "game bridge packed frame size: %d" % [packed.size()]):
		return false
	var unpacked: Dictionary = JCGameBridge.unpack_input_frame(packed)
	if not _check(str(unpacked.get("disposition", "")) == "ok",
			"game bridge unpack: %s" % [unpacked]):
		return false
	var frame: Dictionary = unpacked.get("frame", {})
	if not _check(absf(float(frame.get("move_x", 0.0)) - 1.0) < 0.000001
			and absf(float(frame.get("move_z", 0.0)) + 1.0) < 0.000001
			and int(frame.get("action_bits", 0)) == 5,
			"game bridge unpack round-trip: %s" % [frame]):
		return false
	if not _check(str(JCGameBridge.unpack_input_frame(PackedByteArray([0, 1, 2]))
			.get("disposition", "")) == "error",
			"game bridge wrong-sized unpack"):
		return false
	bytes_bridge.menu_action("loading_complete")
	var replay_step: Dictionary = bytes_bridge.step_input_bytes(packed)
	if not _check(str(replay_step.get("disposition", "")) == "ok",
			"game bridge step_input_bytes: %s" % [replay_step]):
		return false
	if not _check(str(bridge.step_input_bytes(PackedByteArray([0, 1, 2])).get("disposition", ""))
			== "error",
			"game bridge step_input_bytes wrong size"):
		return false
	return true


func _test_game_content() -> bool:
	# Game content service (playability plan W1.1): registration, the no-root
	# error path, closed-state grace and the bridge content surface. Synthetic
	# only — no JC_GAME_ROOT, no corpus, no wall clock (a bogus explicit root
	# is rejected without ever falling back to the environment variable).
	if not _check(ClassDB.class_exists("JCGameContent"),
			"game content: class not registered"):
		return false
	var content := JCGameContent.new()
	if not _check(content != null, "game content: instantiate"):
		return false
	# Closed state: graceful, never fabricates content.
	if not _check(not content.ready(), "game content: closed is not ready"):
		return false
	if not _check(content.resolve("x").size() == 0, "game content: closed resolve is empty"):
		return false
	if not _check(not content.has("x"), "game content: closed has is false"):
		return false
	if not _check(content.cache_key() == "", "game content: closed cache_key is empty"):
		return false
	var bogus: Dictionary = content.open("/definitely/not/an/install/root")
	if not _check(str(bogus.get("disposition", "")) == "error"
			and str((bogus.get("error", {}) as Dictionary).get("code", "")) == "invalid_argument",
			"game content: bogus root rejected: %s" % [bogus]):
		return false
	var typed: Dictionary = content.resolve_lod("x.lod")
	if not _check(str(typed.get("disposition", "")) == "error",
			"game content: closed typed lookup is an error: %s" % [typed]):
		return false
	# The bridge surface: content_open before boot is rejected; boot("")
	# skips content (the boot-without-installation contract).
	if not _check(str(JCGameBridge.new()
			.content_open("/definitely/not/an/install/root").get("disposition", "")) == "error",
			"game content: content_open before boot rejected"):
		return false
	var bridge := JCGameBridge.new()
	var boot_result: Dictionary = bridge.boot("")
	if not _check(str(boot_result.get("disposition", "")) == "ok"
			and str((boot_result.get("content", {}) as Dictionary).get("disposition", ""))
			== "skipped",
			"game content: boot without a root skips content: %s" % [boot_result]):
		return false
	if not _check(not bridge.content_ready(),
			"game content: boot without a root leaves no content"):
		return false
	var info: Dictionary = bridge.content_info()
	if not _check(not bool(info.get("ready", true)) and int(info.get("record_count", -1)) == 0,
			"game content: content_info not ready: %s" % [info]):
		return false
	return true


func _test_streaming() -> bool:
	# Chunk-streaming wiring (playability plan W1.5): the JCStreamingBridge
	# adapter's script surface (stats/drain/observer-event queue), the
	# JCGameBridge start/stop gates and the MultiMesh API the instance path
	# batches through. Synthetic only — no JC_GAME_ROOT, no corpus, no wall
	# clock; the success-path node building needs an installation (the corpus
	# gates live in tests/cpp/test_streaming_wiring.cpp).
	if not _check(ClassDB.class_exists("JCStreamingBridge"),
			"streaming: class not registered"):
		return false
	for method: String in ["start_streaming", "stop_streaming", "streaming_bridge"]:
		if not _check(ClassDB.class_has_method("JCGameBridge", method),
				"streaming: JCGameBridge method %s" % method):
			return false
	var streaming := JCStreamingBridge.new()
	if not _check(streaming != null, "streaming: instantiate"):
		return false
	# The unconfigured stack: inactive, empty, zeroed (never fabricated).
	var stats: Dictionary = streaming.stats()
	if not _check(not bool(stats.get("active", true))
			and int(stats.get("pending", 1)) == 0
			and int(stats.get("live", 1)) == 0
			and int(stats.get("nodes_built", 1)) == 0,
			"streaming: unconfigured stats: %s" % [stats]):
		return false
	var empty_drain: Dictionary = streaming.drain_pending()
	if not _check(str(empty_drain.get("disposition", "")) == "ok"
			and int(empty_drain.get("drained", 1)) == 0,
			"streaming: empty drain: %s" % [empty_drain]):
		return false
	# The observer-event queue drains on the main thread: a terrain attach
	# with no content is a labelled skip (never fabricated); a detach with
	# nothing live is a no-op.
	var terrain_push: Dictionary = streaming.push_observer_event(0, 0, true, true, 1)
	if not _check(str(terrain_push.get("disposition", "")) == "ok"
			and int(terrain_push.get("queued", 0)) == 1,
			"streaming: observer event queued: %s" % [terrain_push]):
		return false
	var terrain_drain: Dictionary = streaming.drain_pending()
	if not _check(str(terrain_drain.get("disposition", "")) == "ok"
			and int(terrain_drain.get("drained", 0)) == 1
			and int(terrain_drain.get("pending", 1)) == 0,
			"streaming: terrain drain: %s" % [terrain_drain]):
		return false
	if not _check(int(streaming.stats().get("nodes_skipped", 0)) == 1
			and int(streaming.stats().get("nodes_built", 0)) == 0,
			"streaming: unresolvable terrain chunk is a labelled skip"):
		return false
	streaming.push_observer_event(0, 0, true, false, 2)
	var detach_drain: Dictionary = streaming.drain_pending()
	if not _check(str(detach_drain.get("disposition", "")) == "ok"
			and int(detach_drain.get("drained", 0)) == 1
			and int(streaming.stats().get("nodes_freed", 1)) == 0,
			"streaming: detach of nothing live: %s" % [detach_drain]):
		return false
	streaming.set_player_cell(100.0, 200.0)
	if not _check(bool(streaming.stats().get("has_player_cell", false)) == true,
			"streaming: player cell recorded"):
		return false
	# JCStreamingBridge is RefCounted: it is released by reference count when
	# it leaves scope (never .free()'d — the engine rejects that).
	streaming = null
	# The game-bridge gates: no boot -> error; boot without content -> skip.
	var game_bridge := JCGameBridge.new()
	var no_boot: Dictionary = game_bridge.start_streaming(null)
	if not _check(str(no_boot.get("disposition", "")) == "error",
			"streaming: start without boot: %s" % [no_boot]):
		return false
	var boot_result: Dictionary = game_bridge.boot("")
	if not _check(str(boot_result.get("disposition", "")) == "ok",
			"streaming: boot: %s" % [boot_result]):
		return false
	var skipped: Dictionary = game_bridge.start_streaming(null)
	if not _check(str(skipped.get("disposition", "")) == "skipped"
			and game_bridge.streaming_bridge() == null,
			"streaming: start without content skips: %s" % [skipped]):
		return false
	var stopped: Dictionary = game_bridge.stop_streaming()
	if not _check(str(stopped.get("disposition", "")) == "ok"
			and not bool(stopped.get("was_active", true)),
			"streaming: stop without a stack: %s" % [stopped]):
		return false
	# The MultiMesh API the instance path batches through (Godot 4.4:
	# MultiMesh is directly instantiable; the instance batching sets the
	# count, the shared mesh and one transform per instance).
	var multimesh := MultiMesh.new()
	if not _check(multimesh != null, "streaming: MultiMesh instantiate"):
		return false
	multimesh.instance_count = 4
	var multimesh_instance := MultiMeshInstance3D.new()
	if not _check(multimesh_instance != null, "streaming: MultiMeshInstance3D instantiate"):
		return false
	multimesh_instance.multimesh = multimesh
	if not _check(multimesh_instance.multimesh == multimesh
			and multimesh.instance_count == 4,
			"streaming: MultiMesh batching API shape"):
		return false
	multimesh_instance.free()
	return true


func _test_sky_water() -> bool:
	# W2.3 sky/atmosphere + W2.4 water surface (playability plan W2.3/W2.4;
	# docs/decoding-reference.md sections 5.10/5.5): the sky setup report +
	# water render report shape/pins, the jc_water ShaderMaterial build and
	# the water surface shape. Synthetic textures only — no corpus, no wall
	# clock. The water texture corpus census lives in
	# tests/cpp/test_water_render_plan.cpp; the scene-node checks live in
	# godot/tests/test_sky_water.gd.
	if not _check(ClassDB.class_exists("JCMaterialBuilder")
			and ClassDB.class_exists("JCGameBridge"),
			"sky/water: classes not registered"):
		return false
	# 1. The sky setup report: shape + pins + determinism.
	var sky: Dictionary = JCGameBridge.sky_setup_report()
	if not _check(str(sky.get("provenance", "")) == "native",
			"sky/water: sky provenance (§5.10)"):
		return false
	var sky_constants: Dictionary = sky.get("constants", {})
	var zenith: Array = sky_constants.get("zenith", [])
	var zenith_ok: bool = zenith.size() == 3
	for axis: int in range(3):
		if (zenith_ok
				and not is_equal_approx(float(zenith[axis]), float([0.16, 0.34, 0.64][axis]))):
			zenith_ok = false
	if not _check(zenith_ok and str(sky_constants.get("provenance", "")) == "native",
			"sky/water: §5.10 constants %s" % [sky_constants]):
		return false
	var fog: Dictionary = sky.get("fog", {})
	if not _check(str(fog.get("godot_mode", "")) == "FOG_MODE_DEPTH"
			and is_equal_approx(float(fog.get("fog_start_m", 0.0)), 1620.0)
			and is_equal_approx(float(fog.get("fog_end_m", 0.0)), 3600.0),
			"sky/water: fog law (§5.10 at far 4000) %s" % [fog]):
		return false
	var light: Dictionary = sky.get("directional_light", {})
	var light_color: Array = light.get("color", [])
	var light_color_ok: bool = light_color.size() == 3
	for axis: int in range(3):
		if (light_color_ok
				and not is_equal_approx(float(light_color[axis]), float([1.0, 0.96, 0.88][axis]))):
			light_color_ok = false
	if not _check(str(light.get("provenance", "")) == "native"
			and is_equal_approx(float(light.get("energy", 0.0)), 0.85)
			and light_color_ok,
			"sky/water: directional light %s" % [light]):
		return false
	# The light basis: +Z along the unit to-sun direction (the node emits
	# along -Z, so the emission is -to_sun: sun -> scene).
	var basis: Dictionary = light.get("basis", {})
	var z_axis: Array = basis.get("z", [])
	var z_ok: bool = z_axis.size() == 3
	var unit: Array = [-0.45, 0.85, 0.55]
	var unit_length: float = sqrt(unit[0] * unit[0] + unit[1] * unit[1] + unit[2] * unit[2])
	for axis: int in range(3):
		if (z_ok
				and not is_equal_approx(float(z_axis[axis]), float(unit[axis]) / unit_length)):
			z_ok = false
	if not _check(z_ok, "sky/water: light basis +Z = to-sun %s" % [basis]):
		return false
	if not _check((sky.get("gaps", []) as Array).size() > 0,
			"sky/water: sun disc/glow gaps documented"):
		return false
	if not _check(JCGameBridge.sky_setup_report().get("fog", {}) == fog,
			"sky/water: sky report determinism"):
		return false
	# 2. The water render report: shape + pins + determinism.
	var water: Dictionary = JCGameBridge.water_render_report()
	var geometry: Dictionary = water.get("geometry", {})
	if not _check(int(geometry.get("strip_count", -1)) == 28
			and int(geometry.get("high_strip_count", -1)) == 13
			and int(geometry.get("low_strip_count", -1)) == 15
			and int(geometry.get("high_primitives", -1)) == 572
			and int(geometry.get("low_primitives", -1)) == 44
			and is_equal_approx(float(geometry.get("water_level_m", 0.0)), 70.0)
			and is_equal_approx(float(geometry.get("tile_size_m", 0.0)), 32.0),
			"sky/water: §5.5 geometry %s" % [geometry]):
		return false
	var water_texture: Dictionary = water.get("texture", {})
	if not _check(int(water_texture.get("record_id", -1)) == 2815089603
			and int(water_texture.get("width", -1)) == 128
			and str(water_texture.get("format", "")) == "A8R8G8B8"
			and str(water_texture.get("provenance", "")) == "decoded",
			"sky/water: §5.5 texture %s" % [water_texture]):
		return false
	var water_uniforms: Dictionary = water.get("uniforms", {})
	var declared: Array = water_uniforms.get("declared", [])
	var declared_ok: bool = true
	for name: String in ["texture_detail", "texture_reflection", "water_c8", "water_c9",
			"reflection_enabled"]:
		if not declared.has(name):
			declared_ok = false
	if not _check(declared_ok
			and not (water_uniforms.get("set", []) as Array).has("texture_reflection")
			and (water_uniforms.get("gaps", []) as Array).is_empty()
			and str(water.get("reflection_default", "")) == "off",
			"sky/water: uniform scan (declared-only) %s" % [water_uniforms]):
		return false
	if not _check(int(water.get("hash", -1))
			== int(JCGameBridge.water_render_report().get("hash", -2)),
			"sky/water: water report hash determinism"):
		return false
	# 2b. W14.12 (C1): the clipmap rule entry + the live plan's no-terrain skip
	#     (the smoke project has no installation, so the labelled single-plane
	#     fallback stays).
	var clipmap: Dictionary = water.get("clipmap", {})
	if not _check(int(clipmap.get("accept_frame4230_tiles", -1)) == 406
			and int(clipmap.get("accept_default_start_triangles", -1)) == 31200
			and str(clipmap.get("provenance", "")) == "decoded",
			"sky/water: clipmap rule pins %s" % [clipmap]):
		return false
	var clip_bridge := JCGameBridge.new()
	clip_bridge.boot("")
	var clip: Dictionary = clip_bridge.water_clipmap_plan(0.0, 70.0, 0.0, 70.0, 0.0)
	if not _check(str(clip.get("disposition", "")) == "skipped"
			and (clip.get("vertices") as PackedVector3Array).is_empty()
			and str(clip.get("reason", "")).contains("terrain"),
			"sky/water: clipmap plan skips without terrain %s" % [clip.get("reason", "")]):
		return false
	# 3. The jc_water material builds with a synthetic texture: ShaderMaterial,
	#    the mapped shader path, the decoded constants, reflection off, no
	#    invented uniforms.
	var texture := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	texture.fill(Color(0.25, 0.5, 0.75, 1.0))
	var tex := ImageTexture.create_from_image(texture)
	var built: Dictionary = JCMaterialBuilder.build_water_material(tex, false)
	if not _check(bool(built.get("built", false))
			and built.get("material") is ShaderMaterial,
			"sky/water: water built %s" % [built.get("reason", "")]):
		return false
	var water_material: ShaderMaterial = built.get("material")
	var water_c8: Vector3 = water_material.get_shader_parameter("water_c8")
	if not _check(water_material.get_shader().resource_path
			== "res://shaders/jc_water.gdshader"
			and str(water_material.get_meta("material_provenance")) == "decoded"
			and is_equal_approx(water_c8.x, 0.293598)
			and is_equal_approx(water_c8.y, 0.814033)
			and is_equal_approx(water_c8.z, 0.501149)
			and is_equal_approx(float(water_material.get_shader_parameter("reflection_enabled")),
					0.0),
			"sky/water: water material (§5.5)"):
		return false
	# The reflection sampler stays unbound (default off — §5.5 verdict).
	if not _check(water_material.get_shader_parameter("texture_reflection") == null
			and water_material.get_shader_parameter("texture_detail") is Texture2D,
			"sky/water: water samplers"):
		return false
	# Missing bytes stand the diagnostic checker in (fallback, §4.3).
	var missing: Dictionary = JCMaterialBuilder.build_water_material(null, true)
	if not _check(bool(missing.get("built", false))
			and missing.get("material") is ShaderMaterial,
			"sky/water: missing-texture built"):
		return false
	var checker: Variant = (missing.get("material") as ShaderMaterial) \
			.get_shader_parameter("texture_detail")
	if not _check(checker != null and checker is Texture2D
			and (checker as Texture2D).get_width() == 8,
			"sky/water: checker stands in"):
		return false
	# 4. The water surface shape (synthetic only — the smoke project has no
	#    scene): one fixed plane at the decoded water level with the jc_water
	#    material, per the native coverage rule from the report.
	var coverage: Dictionary = water.get("scene_coverage", {})
	var surface := MeshInstance3D.new()
	var plane := PlaneMesh.new()
	plane.size = Vector2(float(coverage.get("extent_m", 0.0)), float(coverage.get("extent_m", 0.0)))
	surface.mesh = plane
	surface.material_override = water_material
	surface.position = Vector3(0.0, float(coverage.get("level_m", 0.0)), 0.0)
	if not _check(surface.mesh is PlaneMesh
			and is_equal_approx(float((surface.mesh as PlaneMesh).size.x), 40960.0)
			and is_equal_approx(float(surface.position.y), 70.0)
			and str(coverage.get("provenance", "")) == "native",
			"sky/water: water surface shape (native coverage)"):
		surface.free()
		return false
	surface.free()
	# 5. The t3 texture resolution: an unbooted bridge (no content service)
	#    reports a structured skip — never a crash, never fabricated bytes.
	var bridge := JCGameBridge.new()
	var detail: Dictionary = bridge.water_detail_texture()
	if not _check(str(detail.get("disposition", "")) == "skipped"
			and detail.get("texture") == null
			and int(detail.get("record_id", -1)) == 2815089603,
			"sky/water: water_detail_texture skip without content %s" % [detail]):
		return false
	return true


## W2.5 shadow mask (docs/playability-plan.md W2.5; docs/decoding-reference.md
## §5.6): the report pins (1024^2 X8R8G8B8 white clear, exact receiver rows,
## light basis, 111-writer census, 64 m follow rule, declared-only uniforms),
## hash determinism, the jc_shadow_mask coverage material (black caster /
## white writer) and the follow/receiver helpers. Pure values only.
func _test_shadow_mask() -> bool:
	var report: Dictionary = JCGameBridge.shadow_render_report()
	var target: Dictionary = report.get("target", {})
	if not _check(int(target.get("width", -1)) == 1024
			and int(target.get("height", -1)) == 1024
			and str(target.get("format", "")) == "X8R8G8B8"
			and str(target.get("provenance", "")) == "decoded"
			and int(target.get("captured_black_pixels", -1)) == 1312,
			"shadow: §5.6 target %s" % [target]):
		return false
	var clear: Array = target.get("clear_color", [])
	if not _check(clear.size() == 4
			and is_equal_approx(float(clear[0]), 1.0)
			and is_equal_approx(float(clear[1]), 1.0)
			and is_equal_approx(float(clear[2]), 1.0),
			"shadow: white clear %s" % [clear]):
		return false
	var receiver: Dictionary = report.get("receiver", {})
	var rows: Array = receiver.get("rows", [])
	if not _check(rows.size() == 3
			and is_equal_approx(float(rows[0][0]), 0.00361076)
			and is_equal_approx(float(rows[0][3]), -81.819)
			and is_equal_approx(float(rows[2][0]), -0.000693778)
			and is_equal_approx(float(receiver.get("depth_span_m", 0.0)), 395.26481),
			"shadow: §5.6 receiver rows %s" % [rows]):
		return false
	var light: Dictionary = report.get("light", {})
	var basis: Dictionary = light.get("basis", {})
	var z_axis: Array = basis.get("z", [])
	var x_axis: Array = basis.get("x", [])
	var y_axis: Array = basis.get("y", [])
	var z := Vector3(float(z_axis[0]), float(z_axis[1]), float(z_axis[2]))
	var x := Vector3(float(x_axis[0]), float(x_axis[1]), float(x_axis[2]))
	var y := Vector3(float(y_axis[0]), float(y_axis[1]), float(y_axis[2]))
	if not _check(str(light.get("direction_provenance", "")) == "decoded"
			and str(basis.get("provenance", "")) == "native"
			and absf(x.dot(y)) < 0.00001 and absf(x.dot(z)) < 0.00001
			and x.cross(y).distance_to(z) < 0.00001,
			"shadow: light basis %s" % [basis]):
		return false
	var casters: Dictionary = report.get("casters", {})
	var writers: Dictionary = casters.get("captured_writers", {})
	if not _check(int(writers.get("total", -1)) == 111
			and int(writers.get("black_point_instanced", -1)) == 41
			and int(writers.get("white_point_instanced", -1)) == 41
			and int(writers.get("skinned_player", -1)) == 23
			and int(writers.get("vegetation", -1)) == 6
			and not bool(casters.get("receiver_depth_compare", true)),
			"shadow: §5.6 caster census %s" % [writers]):
		return false
	var follow: Dictionary = report.get("follow", {})
	if not _check(is_equal_approx(float(follow.get("cell_size_m", 0.0)), 64.0),
			"shadow: 64 m follow cells"):
		return false
	var overlay: Dictionary = report.get("overlay", {})
	if not _check(overlay.get("declared", []) == ["coverage_color"]
			and overlay.get("wanted", []) == ["coverage_color"]
			and (overlay.get("gaps", []) as Array).is_empty(),
			"shadow: declared-only uniforms %s" % [overlay]):
		return false
	if not _check(int(report.get("hash", -1))
			== int(JCGameBridge.shadow_render_report().get("hash", -2)),
			"shadow: report hash determinism"):
		return false
	# The coverage material: black by default, white for the white writers.
	var built: Dictionary = JCMaterialBuilder.build_shadow_mask_material(false)
	if not _check(bool(built.get("built", false))
			and built.get("material") is ShaderMaterial,
			"shadow: material built %s" % [built.get("reason", "")]):
		return false
	var material: ShaderMaterial = built.get("material")
	var coverage: Vector3 = material.get_shader_parameter("coverage_color")
	if not _check(material.get_shader().resource_path
			== "res://shaders/jc_shadow_mask.gdshader"
			and coverage.is_equal_approx(Vector3(0.0, 0.0, 0.0))
			and str(material.get_meta("caster_side")) == "true",
			"shadow: black coverage material"):
		return false
	var white: Dictionary = JCMaterialBuilder.build_shadow_mask_material(true)
	if not _check(white.get("material") is ShaderMaterial
			and ((white.get("material") as ShaderMaterial)
				.get_shader_parameter("coverage_color") as Vector3)
				.is_equal_approx(Vector3(1.0, 1.0, 1.0)),
			"shadow: white writer material"):
		return false
	# The follow rule helpers: the captured eye is the identity cell.
	var captured_eye := Vector3(14803.628, 123.680, -13790.794)
	var captured_centre := Vector3(14729.7539, 66.9762, -13768.7523)
	if not _check(JCGameBridge.shadow_follow_centre(captured_eye)
			.is_equal_approx(captured_centre)
			and JCGameBridge.shadow_follow_centre(
				captured_eye + Vector3(64.0, 0.0, 0.0)).x
				> captured_centre.x + 63.9,
			"shadow: follow helper"):
		return false
	var uv: Vector3 = JCGameBridge.shadow_receiver_uv(captured_centre)
	if not _check(absf(uv.x - 0.5) < 0.01 and absf(uv.y - 0.5) < 0.01,
			"shadow: receiver UV at the centre %s" % [uv]):
		return false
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
	if not _test_mission_world_assembler():
		return
	if not _test_texture_bridge():
		return
	if not _test_hud_art():
		return
	if not _test_world_textures():
		return
	if not _test_material_plan():
		return
	if not _test_terrain_material():
		return
	if not _test_mission_bridge():
		return
	if not _test_mission_invalid():
		return
	if not _test_physics_bridge():
		return
	if not _test_physics_bridge_capsule():
		return
	if not _test_physics_bridge_invalid():
		return
	if not _test_physics_bridge_populate():
		return
	if not _test_character_bridge():
		return
	if not _test_character_bridge_invalid():
		return
	if not _test_character_skinned():
		return
	if not _test_character_on_rig():
		return
	if not _test_actor_bridge():
		return
	if not _test_spawn_bridge():
		return
	if not _test_game_bridge():
		return
	if not _test_game_content():
		return
	if not _test_streaming():
		return
	if not _test_sky_water():
		return
	if not _test_shadow_mask():
		return
	var probe := JCProbe.new()
	var info: Dictionary = probe.get_build_info()
	print("JC_EXTENSION_SMOKE_OK name=%s version=%s build_type=%s" % [
		info.get("name", ""), info.get("version", ""), info.get("build_type", "")
	])
	quit(0)
