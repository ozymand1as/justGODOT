extends "res://tests/test_case.gd"

## Tests for the native JCCharacterBridge skinned-mesh build and animation
## playback (playability plan W3.1/W3.2): build_character returns the
## Skeleton3D + AnimationPlayer + skinned MeshInstance3D + Skin structure, the
## playback passthroughs advance/seek deterministically at the fixed
## simulation delta (no wall clock), and every malformed input is a
## structured error. Synthetic bytes only — no install root, no corpus.
##
## The suite needs the native extension (ClassDB class JCCharacterBridge).
## When it is not loaded (a bare CI checkout), every test returns early: the
## run_tests.gd contract. The fixture builders mirror the extension smoke's
## (tests/cpp/extension_smoke/smoke.gd); the ANIM rotation key ships a
## normalized quaternion (docs/decoding-reference.md section 3.2), which the
## Godot 4.4 rotation tracks require.

const H_ZERO := 0x0000
const H_HALF := 0x3800
const H_ONE := 0x3C00
const H_NEG_ONE := 0xBC00

const QUAD_POSITIONS := [
	[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
]
const QUAD_INDICES := [0, 1, 2, 0, 2, 3]

const FIXED_DELTA := 1.0 / 120.0


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCCharacterBridge"):
		return null
	return ClassDB.instantiate("JCCharacterBridge") as RefCounted


# --- little-endian fixture writers (same bit table as the smoke) --------------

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
	fail("fixture float not in the bit table: %f" % value)
	return 0


func _put_u8(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)


func _put_u16(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)
	bytes.append((value >> 16) & 0xFF)
	bytes.append((value >> 24) & 0xFF)


func _put_f32(bytes: PackedByteArray, value: float) -> void:
	_put_u32(bytes, _f32_bits(value))


func _put_str(bytes: PackedByteArray, text: String) -> void:
	_put_u32(bytes, text.length())
	bytes.append_array(text.to_utf8_buffer())


func _put_u32_at(bytes: PackedByteArray, at: int, value: int) -> void:
	for shift in range(0, 32, 8):
		bytes[at + (shift / 8)] = (value >> shift) & 0xFF


func _put_i32_at(bytes: PackedByteArray, at: int, value: int) -> void:
	_put_u32_at(bytes, at, value)


func _put_f32_at(bytes: PackedByteArray, at: int, value: float) -> void:
	_put_u32_at(bytes, at, _f32_bits(value))


# --- SKL v1 fixture: root_bone / child_a / child_b (docs section 3.1) ---------

func _skl_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("SKL".to_utf8_buffer())
	_put_u32(bytes, 1)  # version 1
	_put_u32(bytes, 3)  # bone count
	_put_str(bytes, "root_bone")
	var payload: int = bytes.size()
	bytes.resize(payload + 140)
	_put_i32_at(bytes, payload + 72, -1)
	_put_str(bytes, "child_a")
	payload = bytes.size()
	bytes.resize(payload + 140)
	_put_f32_at(bytes, payload + 60, 1.0)
	_put_f32_at(bytes, payload + 64, 0.5)
	_put_f32_at(bytes, payload + 68, 0.25)
	_put_i32_at(bytes, payload + 72, 0)
	_put_str(bytes, "child_b")
	payload = bytes.size()
	bytes.resize(payload + 140)
	_put_f32_at(bytes, payload + 60, -1.0)
	_put_f32_at(bytes, payload + 64, 0.75)
	_put_f32_at(bytes, payload + 68, 0.5)
	_put_i32_at(bytes, payload + 72, 1)
	return bytes


# --- ANIM v2 fixture: child_a (2 rotation + 2 translation keys), child_b ------

func _anim_bytes() -> PackedByteArray:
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
	# Key t=0.5: the normalized quaternion (0, 1, 0, 0) — a 180-degree yaw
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
	_put_u16(bytes, 0x3000)
	_put_u16(bytes, H_ZERO)
	# Key t=1.0: translation (-1.0, 0.75, 0.5).
	_put_u16(bytes, H_NEG_ONE)
	_put_u16(bytes, 0x3A00)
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


# --- skinned RBMDL fixture: palette maps to global skeleton bone 2 ------------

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


func _put_skinned_block(bytes: PackedByteArray, bone_index: int) -> void:
	_put_u32(bytes, 3)  # skinned SoA family word
	_put_u32(bytes, 4)  # vertex count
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


func _skinned_rbm_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "ShirtSkinnedBump")
	_put_skinned_block(bytes, 2)
	return bytes


func _clips() -> Array:
	return [{"name": "clip", "bytes": _anim_bytes()}]


# --- tests ---------------------------------------------------------------------

func test_class_is_registered() -> void:
	if not ClassDB.class_exists("JCCharacterBridge"):
		return # extension not loaded; nothing to test
	expect_true(true, "JCCharacterBridge is registered in ClassDB")


func test_build_character_structure() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	expect_eq(str(result.get("disposition", "")), "ok", "build_character disposition")
	var skeleton: Skeleton3D = result.get("skeleton")
	var player: AnimationPlayer = result.get("player")
	var mesh_instance: MeshInstance3D = result.get("skinned")
	var skin: Skin = result.get("skin")
	expect_true(skeleton != null, "skeleton is present")
	expect_true(player != null, "player is present")
	expect_true(mesh_instance != null, "skinned mesh is present")
	expect_true(skin != null, "skin is present")
	expect_true((result.get("error", {}) as Dictionary).is_empty(), "error is empty")
	if skeleton == null or player == null or mesh_instance == null or skin == null:
		return

	# Node ownership: the player and the skinned mesh are children of the
	# skeleton (freeing it frees them); the mesh binds back through "..".
	expect_true(player.get_parent() == skeleton, "player is a skeleton child")
	expect_true(mesh_instance.get_parent() == skeleton, "mesh is a skeleton child")
	expect_true(mesh_instance.get_skeleton_path() == NodePath(".."), "skeleton NodePath ..")
	expect_true(mesh_instance.get_skin() == skin, "mesh carries the skin resource")

	# Skeleton: three bones with the decoded parents.
	expect_eq(skeleton.get_bone_count(), 3, "skeleton bone count")
	expect_eq(str(skeleton.get_bone_name(0)), "root_bone", "bone 0 name")
	expect_eq(int(skeleton.get_bone_parent(1)), 0, "bone 1 parent")
	expect_eq(int(skeleton.get_bone_parent(2)), 1, "bone 2 parent")

	# The playback contract: MANUAL processing, speed scale 1.0 — playback
	# advances only through advance(delta) at the fixed simulation delta.
	expect_eq(int(player.get_callback_mode_process()),
			AnimationMixer.ANIMATION_CALLBACK_MODE_PROCESS_MANUAL, "manual callback mode")
	expect_true(is_equal_approx(player.get_speed_scale(), 1.0), "speed scale stays 1.0")
	expect_true(player.has_animation("clip"), "clip is in the player")
	expect_true((result.get("animations", []) as PackedStringArray) == PackedStringArray(["clip"]),
			"animations list")

	# Skin: one named bind per skeleton bone, inverse binds from jc_skinning
	# (identity for the root, negated composed bind translation for child_a).
	expect_eq(skin.get_bind_count(), 3, "skin bind count")
	expect_eq(str(skin.get_bind_name(0)), "root_bone", "bind 0 name")
	expect_eq(str(skin.get_bind_name(1)), "child_a", "bind 1 name")
	expect_eq(str(skin.get_bind_name(2)), "child_b", "bind 2 name")
	expect_true(skin.get_bind_pose(0).origin == Vector3.ZERO, "bind 0 is the identity")
	expect_true(skin.get_bind_pose(1).origin == Vector3(-1.0, -0.5, -0.25),
			"bind 1 is the negated bind global")

	# Mesh: one surface, four vertices, skin arrays normalized (slot 2
	# carries the palette-mapped bone 2 with weight 1.0).
	var mesh: Mesh = mesh_instance.mesh
	expect_true(mesh != null and mesh.get_surface_count() == 1, "mesh surface count")
	if mesh == null:
		return
	expect_eq(mesh.surface_get_array_len(0), 4, "mesh vertex count")
	var arrays: Array = mesh.surface_get_arrays(0)
	var bones: PackedInt32Array = arrays[Mesh.ARRAY_BONES]
	var weights: PackedFloat32Array = arrays[Mesh.ARRAY_WEIGHTS]
	expect_eq(bones.size(), 16, "bones array size")
	expect_eq(int(bones[2]), 2, "palette-mapped bone index")
	expect_eq(weights.size(), 16, "weights array size")
	expect_true(is_equal_approx(weights[2], 1.0), "normalized weight")

	# The report: provenance labels, counts, hashes.
	var report: Dictionary = result.get("report", {})
	expect_eq(int(report.get("bone_count", -1)), 3, "report bone count")
	expect_eq(int(report.get("clip_count", -1)), 1, "report clip count")
	expect_eq(str(report.get("skinned_disposition", "")), "built", "skinned disposition")
	expect_eq(int(report.get("surface_count", -1)), 1, "report surface count")
	expect_eq(int(report.get("skinned_vertex_count", -1)), 4, "report vertex count")
	expect_eq(int(report.get("skin_bind_count", -1)), 3, "report bind count")
	expect_eq(bool(report.get("remapped", true)), false, "no redistribution")
	expect_true(int(report.get("pose_hash", 0)) != 0, "pose hash is set")
	expect_true(int(report.get("mesh_hash", 0)) != 0, "mesh hash is set")
	var prov: Dictionary = report.get("provenance", {})
	expect_eq(str(prov.get("skin_stream", "")), "decoded", "skin stream provenance")
	expect_eq(str(prov.get("skinning_formulas", "")), "decoded", "formulas provenance")
	expect_eq(str(prov.get("skin_bind_poses", "")), "decoded", "bind pose provenance")
	expect_eq(str(prov.get("godot_mapping", "")), "native", "godot mapping provenance")
	expect_eq(str(prov.get("playback_wiring", "")), "native", "playback provenance")


func test_build_character_determinism() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var first: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	var second: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	expect_eq(str(first.get("disposition", "")), "ok", "first build")
	expect_eq(str(second.get("disposition", "")), "ok", "second build")
	var first_report: Dictionary = first.get("report", {})
	var second_report: Dictionary = second.get("report", {})
	expect_eq(int(first_report.get("pose_hash", 0)), int(second_report.get("pose_hash", 0)),
			"pose hash is deterministic")
	expect_eq(int(first_report.get("mesh_hash", 0)), int(second_report.get("mesh_hash", 0)),
			"mesh hash is deterministic")
	# Free both characters (the second is the live playback target; the
	# bridge resolves the cache through the ObjectID, so freeing never
	# dangles).
	for entry: Dictionary in [first, second]:
		var built: Skeleton3D = entry.get("skeleton")
		if built != null:
			built.free()


func test_build_character_skip_path() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# An empty RBM payload is a structured skip, not an error.
	var empty_result: Dictionary = bridge.build_character(_skl_bytes(), _clips(), PackedByteArray())
	expect_eq(str(empty_result.get("disposition", "")), "ok", "empty RBM builds")
	expect_true(empty_result.get("skinned") == null, "empty RBM has no skinned mesh")
	expect_true(empty_result.get("skin") == null, "empty RBM has no skin")
	expect_true(empty_result.get("player") != null, "empty RBM still builds the player")
	var report: Dictionary = empty_result.get("report", {})
	expect_eq(str(report.get("skinned_disposition", "")), "skipped", "skip disposition")
	expect_true(str(report.get("skipped_reason", "")) != "", "skip reason")
	var built: Skeleton3D = empty_result.get("skeleton")
	if built != null:
		built.free()
	# A parsed RBMDL whose material carries no skin stream skips the same way.
	var diffuse := PackedByteArray()
	_put_header(diffuse, 1)
	_put_material_prefix(diffuse, "Diffuse")
	_put_u32(diffuse, 3)
	_put_u32(diffuse, 4)
	for i in range(4):
		_put_f32(diffuse, 0.0)
		_put_f32(diffuse, 0.0)
		_put_f32(diffuse, 0.0)
		diffuse.append_array(PackedByteArray([255, 128, 0, 0]))
		_put_f32(diffuse, 0.25 + 0.25 * i)
		_put_f32(diffuse, 0.5)
	_put_u32(diffuse, 0xdeadbeef)
	_put_u32(diffuse, 6)
	for index in QUAD_INDICES:
		_put_u16(diffuse, index)
	_put_u32(diffuse, 0x89ABCDEF)
	var gated: Dictionary = bridge.build_character(_skl_bytes(), _clips(), diffuse)
	expect_eq(str(gated.get("disposition", "")), "ok", "non-skinned RBM builds")
	expect_true(gated.get("skinned") == null, "non-skinned RBM has no skinned mesh")
	var gated_report: Dictionary = gated.get("report", {})
	expect_eq(str(gated_report.get("skinned_disposition", "")), "skipped",
			"non-skinned skip disposition")
	var gated_skeleton: Skeleton3D = gated.get("skeleton")
	if gated_skeleton != null:
		gated_skeleton.free()


func test_build_character_errors() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# Malformed SKL bytes: structured error, no nodes.
	var bad: Dictionary = bridge.build_character(PackedByteArray([1, 2, 3]), _clips(),
			_skinned_rbm_bytes())
	expect_eq(str(bad.get("disposition", "")), "error", "malformed SKL disposition")
	expect_true(bad.get("skeleton") == null, "malformed SKL builds no skeleton")
	var error: Dictionary = bad.get("error", {})
	expect_eq(str(error.get("code", "")), "malformed", "malformed SKL error code")
	# A clip entry without name/bytes is a structured error.
	var missing: Dictionary = bridge.build_character(_skl_bytes(), [{"bytes": _anim_bytes()}],
			_skinned_rbm_bytes())
	expect_eq(str(missing.get("disposition", "")), "error", "clip without name")
	# An empty clip name is a structured error.
	var empty_name: Dictionary = bridge.build_character(_skl_bytes(),
			[{"name": "", "bytes": _anim_bytes()}], _skinned_rbm_bytes())
	expect_eq(str(empty_name.get("disposition", "")), "error", "empty clip name")
	# Duplicate clip names are a structured error.
	var duplicate: Dictionary = bridge.build_character(_skl_bytes(), _clips() + _clips(),
			_skinned_rbm_bytes())
	expect_eq(str(duplicate.get("disposition", "")), "error", "duplicate clip names")
	# Malformed ANIM bytes name the clip as the error source.
	var bad_anim: Dictionary = bridge.build_character(_skl_bytes(),
			[{"name": "clip", "bytes": PackedByteArray([0xFF, 0xFE])}], _skinned_rbm_bytes())
	expect_eq(str(bad_anim.get("disposition", "")), "error", "malformed clip")
	expect_eq(str((bad_anim.get("error", {}) as Dictionary).get("source", "")), "clip",
			"clip name is the error source")


func test_playback_determinism() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	expect_eq(str(result.get("disposition", "")), "ok", "build")
	var skeleton: Skeleton3D = result.get("skeleton")
	if skeleton == null:
		return
	expect_eq(str(bridge.play("clip").get("disposition", "")), "ok", "play")
	# Two advances of the same fixed delta land at the same position, and a
	# fresh bridge replaying the same deltas agrees exactly.
	expect_eq(str(bridge.advance(FIXED_DELTA).get("disposition", "")), "ok", "first advance")
	var first_position: float = float(bridge.playback_position().get("position", -1.0))
	expect_true(is_equal_approx(first_position, FIXED_DELTA), "position after one delta")
	expect_eq(str(bridge.advance(FIXED_DELTA).get("disposition", "")), "ok", "second advance")
	var second_position: float = float(bridge.playback_position().get("position", -1.0))
	expect_true(is_equal_approx(second_position, 2.0 * FIXED_DELTA), "position after two deltas")
	var replay := _bridge_or_skip()
	replay.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	replay.play("clip")
	replay.advance(FIXED_DELTA)
	replay.advance(FIXED_DELTA)
	expect_eq(float(replay.playback_position().get("position", -1.0)), second_position,
			"replay reaches the same position")
	# pause() holds the position; stop() resets it.
	expect_eq(str(bridge.pause().get("disposition", "")), "ok", "pause")
	expect_eq(str(bridge.stop().get("disposition", "")), "ok", "stop")
	var stopped: float = float(bridge.playback_position().get("position", -1.0))
	expect_true(is_zero_approx(stopped), "stop resets the cursor")
	# Error paths: an unknown clip and a negative delta are structured
	# errors, never a crash.
	expect_true(not (bridge.play("missing").get("error", {}) as Dictionary).is_empty(),
			"unknown clip is a structured error")
	expect_true(not (bridge.advance(-1.0).get("error", {}) as Dictionary).is_empty(),
			"negative delta is a structured error")
	skeleton.free()
	# A freed character invalidates the cached target: a structured error.
	expect_true(not (bridge.play("clip").get("error", {}) as Dictionary).is_empty(),
			"freed character is a structured error")


func test_seek_sets_pose() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	var skeleton: Skeleton3D = result.get("skeleton")
	if skeleton == null:
		return
	# seek(t) sets the cursor and applies the pose immediately: t=0.5 hits
	# the exact keys (normalized quaternion (0, 1, 0, 0), translation
	# midpoint (0, 0.625, 0.3125) from the f16 keys 0.125 -> 0.5).
	expect_eq(str(bridge.play("clip").get("disposition", "")), "ok", "play")
	expect_eq(str(bridge.seek(0.5).get("disposition", "")), "ok", "seek")
	var position: float = float(bridge.playback_position().get("position", -1.0))
	expect_true(is_equal_approx(position, 0.5), "seek sets the playback position")
	var pose_rotation: Quaternion = skeleton.get_bone_pose_rotation(1)
	var pose_position: Vector3 = skeleton.get_bone_pose_position(1)
	expect_true(pose_rotation.is_equal_approx(Quaternion(0.0, 1.0, 0.0, 0.0)),
			"seek applies the rotation key (%s)" % pose_rotation)
	expect_true(pose_position.is_equal_approx(Vector3(0.0, 0.625, 0.3125)),
			"seek applies the translation key (%s)" % pose_position)
	# Seeking back restores the earlier pose deterministically.
	expect_eq(str(bridge.seek(0.0).get("disposition", "")), "ok", "seek back")
	var back_position: float = float(bridge.playback_position().get("position", -1.0))
	expect_true(is_zero_approx(back_position), "seek back resets the cursor")
	expect_true(skeleton.get_bone_pose_rotation(1).is_equal_approx(Quaternion.IDENTITY),
			"seek back restores the identity pose")
	skeleton.free()


func test_root_motion() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.build_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	var skeleton: Skeleton3D = result.get("skeleton")
	if skeleton == null:
		return
	# The fixture clip has no track for the skeleton's root bone
	# ("root_bone"): the sample is a structured present=false with the zero
	# translation, never an error (docs section 3.3 TravelFrame; the
	# simulation owns the cursor and the movement integration).
	var root: Dictionary = bridge.root_motion("clip", 0.0)
	expect_eq(str(root.get("disposition", "")), "ok", "root motion disposition")
	expect_eq(bool(root.get("present", true)), false, "root track absent")
	expect_true(root.get("translation") == Vector3.ZERO, "root translation is zero")
	# An unknown clip name is a structured error.
	expect_true(not (bridge.root_motion("missing", 0.0).get("error", {}) as Dictionary).is_empty(),
			"unknown clip is a structured error")
	skeleton.free()
