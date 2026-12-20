extends "res://tests/test_case.gd"

## Tests for the W3.3/W3.4 animation seam (playability plan W3.3/W3.4): the
## sim-side JcAnimCursor mapping table (scripts/anim_state.gd), the player
## character on the PlayerRig (game_root.build_player_character with explicit
## synthetic bytes), the weapon-attach socket, and the cursor -> clip/seek
## driver determinism. Synthetic bytes only — no corpus, no install root.
##
## The suite needs the native extension (JCCharacterBridge) for the
## character-on-rig cases; those tests return early when it is not loaded
## (the run_tests.gd contract). The mapping-table tests are pure GDScript and
## always run. The fixture builders mirror test_character_skinned.gd (the
## ANIM rotation keys ship normalized quaternions; docs section 3.2).

const JCGameRoot = preload("res://scripts/game_root.gd")
const JCAnimState = preload("res://scripts/anim_state.gd")

const H_ZERO := 0x0000
const H_HALF := 0x3800
const H_ONE := 0x3C00
const H_NEG_ONE := 0xBC00

const QUAD_POSITIONS := [
	[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
]
const QUAD_INDICES := [0, 1, 2, 0, 2, 3]


# --- pure mapping-table tests (always run) -------------------------------------

func test_state_names_are_stable() -> void:
	begin_test("state_names_are_stable")
	# W4.5: Swim appended at ordinal 15 (count 16); every pre-W4.5 ordinal
	# keeps its value.
	expect_eq(JCAnimState.STATE_COUNT, 16, "the state set has 16 members")
	expect_eq(JCAnimState.state_name(0), "idle", "state 0 is idle")
	expect_eq(JCAnimState.state_name(14), "dead", "state 14 is dead")
	expect_eq(JCAnimState.state_name(15), "swim", "state 15 is swim")
	expect_eq(JCAnimState.state_name(-1), "unknown", "negative ordinals read unknown")
	expect_eq(JCAnimState.state_name(16), "unknown", "ordinals above the set read unknown")


func test_state_clips_cover_every_state() -> void:
	begin_test("state_clips_cover_every_state")
	for index: int in range(JCAnimState.STATE_COUNT):
		var name: String = JCAnimState.state_name(index)
		var clip: String = JCAnimState.clip_for_state(name)
		expect_false(clip.is_empty(), "state %s maps to a clip" % name)
		expect_true(JCAnimState.STATE_CLIPS.has(name), "state %s has a table row" % name)
	expect_eq(JCAnimState.clip_for_state("walk"), "wk_fwd", "walk maps to the walk clip")
	expect_eq(JCAnimState.clip_for_state("run"), "sprnt_fwd", "run maps to the sprint clip")
	expect_eq(JCAnimState.clip_for_state("nonexistent"), JCAnimState.FALLBACK_CLIP,
		"unknown names fall back")
	# Deterministic: the same input maps to the same clip every call.
	expect_eq(JCAnimState.clip_for_state("idle"), JCAnimState.clip_for_state("idle"),
		"the mapping is deterministic")


func test_wrap_time_is_deterministic_and_safe() -> void:
	begin_test("wrap_time_is_deterministic_and_safe")
	expect_eq(JCAnimState.wrap_time(0.5, 1.0), 0.5, "a time inside the clip passes through")
	expect_true(absf(JCAnimState.wrap_time(1.25, 1.0) - 0.25) < 0.0000001,
		"a time past the clip wraps")
	expect_eq(JCAnimState.wrap_time(5.0, 0.0), 0.0, "a zero duration collapses to 0")
	expect_eq(JCAnimState.wrap_time(5.0, -1.0), 0.0, "a negative duration collapses to 0")
	expect_eq(JCAnimState.wrap_time(-1.0, 1.0), 0.0, "a negative time clamps to 0")
	expect_true(absf(JCAnimState.wrap_time(2.5, 1.0) - JCAnimState.wrap_time(2.5, 1.0)) < 0.0000001,
		"the wrap is deterministic")


func test_seek_policy_mirrors_the_sim() -> void:
	begin_test("seek_policy_mirrors_the_sim")
	expect_eq(JCAnimState.seek_for_state(1, -1), JCAnimState.SEEK_RESTART,
		"the first application restarts")
	expect_eq(JCAnimState.seek_for_state(1, 0), JCAnimState.SEEK_RESTART,
		"a state change restarts")
	expect_eq(JCAnimState.seek_for_state(1, 1), JCAnimState.SEEK_CONTINUE,
		"a held state continues")


## W7.4: the gunner pose mapping. The authored binding comes from the vehicle
## snapshot (using_mtd_gun.anim); the driver keeps the native drive stand-in
## until the .as decode lands. Only a mounted gunner seat produces a row.
func test_gunner_pose_mapping() -> void:
	begin_test("gunner_pose_mapping")
	var vehicle := {
		"mounted": true,
		"seat_kind": 1, # gunner
		"gunner_clip": "using_mtd_gun.anim",
		"gunner_pelvis_height": 0.49,
		"gun_yaw": 0.5,
		"gun_pitch": -0.1,
		"gun_recoil": 0.014,
		"gun_shots": 3,
	}
	var row: Dictionary = JCAnimState.gunner_pose(vehicle)
	expect_eq(str(row.get("clip", "")), "using_mtd_gun.anim", "binding recorded")
	expect_eq(str(row.get("driver_clip", "")), JCAnimState.clip_for_state("drive"),
		"native drive stand-in")
	expect_true(absf(float(row.get("pelvis_height", 0.0)) - 0.49) < 0.000001,
		"authored pelvis height")
	expect_true(absf(float(row.get("yaw", 0.0)) - 0.5) < 0.000001, "aim yaw")
	expect_true(absf(float(row.get("pitch", 0.0)) - (-0.1 + 0.014)) < 0.000001,
		"pitch includes the recoil kick")
	expect_eq(int(row.get("shots", 0)), 3, "shot census")
	# A driver seat, an unmounted mount and an empty block produce no row.
	expect_true(JCAnimState.gunner_pose({"mounted": true, "seat_kind": 0}).is_empty(),
		"driver seat has no gunner pose")
	expect_true(JCAnimState.gunner_pose({"mounted": false, "seat_kind": 1}).is_empty(),
		"unmounted has no gunner pose")
	expect_true(JCAnimState.gunner_pose({}).is_empty(), "empty block is guarded")


# --- fixture builders (SKL v1 / ANIM v2 / skinned RBM, docs sections 3.1-3.3) ---

func _put_u8(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)


func _put_u16(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	for shift: int in [0, 8, 16, 24]:
		bytes.append((value >> shift) & 0xFF)


func _put_f32(bytes: PackedByteArray, value: float) -> void:
	var bits: int = 0
	match value:
		0.0:
			bits = 0x00000000
		1.0:
			bits = 0x3F800000
		-1.0:
			bits = 0xBF800000
		0.25:
			bits = 0x3E800000
		0.5:
			bits = 0x3F000000
		0.75:
			bits = 0x3F400000
		_:
			fail("fixture float not in the bit table: %f" % value)
			return
	_put_u32(bytes, bits)


func _put_str(bytes: PackedByteArray, text: String) -> void:
	var encoded: PackedByteArray = text.to_utf8_buffer()
	_put_u32(bytes, encoded.size())
	bytes.append_array(encoded)


func _put_i32_at(bytes: PackedByteArray, at: int, value: int) -> void:
	for offset: int in range(4):
		bytes[at + offset] = (value >> (offset * 8)) & 0xFF


func _put_f32_at(bytes: PackedByteArray, at: int, value: float) -> void:
	var bits: int = 0
	match value:
		0.0:
			bits = 0x00000000
		1.0:
			bits = 0x3F800000
		-1.0:
			bits = 0xBF800000
		0.25:
			bits = 0x3E800000
		0.5:
			bits = 0x3F000000
		0.75:
			bits = 0x3F400000
		_:
			fail("fixture float not in the bit table: %f" % value)
			return
	for offset: int in range(4):
		bytes[at + offset] = (bits >> (offset * 8)) & 0xFF


## A 4-bone SKL: root_bone, child_a, child_b and attach_right (the shipped
## weapon-attach bone name) so the socket path is exercised on synthetic
## bytes.
func _skl_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("SKL".to_utf8_buffer())
	_put_u32(bytes, 1)  # version 1
	_put_u32(bytes, 4)  # bone count
	var names: Array[String] = ["root_bone", "child_a", "child_b", "attach_right"]
	var parents: Array[int] = [-1, 0, 1, 2]
	var translations: Array[float] = [0.0, 0.5, 1.0, -1.0]
	for index: int in range(4):
		_put_str(bytes, names[index])
		var payload: int = bytes.size()
		bytes.resize(payload + 140)
		_put_f32_at(bytes, payload + 60, translations[index])
		_put_f32_at(bytes, payload + 64, 0.25 * float(index % 2))
		_put_f32_at(bytes, payload + 68, 0.75 * float(index % 2))
		_put_i32_at(bytes, payload + 72, parents[index])
	return bytes


func _anim_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("ANIM".to_utf8_buffer())
	_put_u32(bytes, 2)  # version 2
	_put_f32(bytes, 0.0)  # unknown_08 (preserved, unused)
	_put_f32(bytes, 1.0)  # duration, seconds
	_put_u32(bytes, 1)  # track count
	# Track "child_a": two rotation + two translation keys.
	_put_str(bytes, "child_a")
	_put_str(bytes, "child_a")
	_put_u32(bytes, 2)  # rotation key count
	# Key t=0: identity quaternion.
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ONE)
	# Key t=0.5: the normalized quaternion (0, 1, 0, 0) — a 180-degree yaw.
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_ZERO)
	_put_u32(bytes, 2)  # translation key count
	_put_u16(bytes, 0)  # separator before the keys
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, 0x3000)
	_put_u16(bytes, H_ZERO)
	_put_u16(bytes, H_NEG_ONE)
	_put_u16(bytes, 0x3A00)
	_put_u16(bytes, H_HALF)
	_put_u16(bytes, H_ONE)
	_put_u16(bytes, 0)  # separator after the keys
	return bytes


func _put_header(bytes: PackedByteArray, material_count: int) -> void:
	_put_u32(bytes, 5)  # format version
	bytes.append_array("RBMDL".to_utf8_buffer())
	_put_u32(bytes, 1)  # lod
	_put_u32(bytes, 3)  # flags
	_put_u32(bytes, 1)  # unknown_11
	for axis: int in range(3):
		_put_f32(bytes, -1.0)  # bounds min
	for axis: int in range(3):
		_put_f32(bytes, 1.0)  # bounds max
	_put_u32(bytes, material_count)


func _put_material_prefix(bytes: PackedByteArray, material_name: String) -> void:
	_put_str(bytes, material_name)
	_put_str(bytes, "a.dds")
	_put_str(bytes, "")
	_put_str(bytes, "")
	_put_str(bytes, "")
	for i: int in range(12):
		_put_f32(bytes, 1.0)
	for i: int in range(4):
		_put_f32(bytes, 0.0)
	_put_f32(bytes, 1.0)  # opacity


func _put_skinned_block(bytes: PackedByteArray, bone_index: int) -> void:
	_put_u32(bytes, 3)  # skinned SoA family word
	_put_u32(bytes, 4)  # vertex count
	for position: Array in QUAD_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
	_put_u32(bytes, 4)  # repeated count
	for i: int in range(4):
		bytes.append_array(PackedByteArray([255, 127, 127, 128]))  # encoded normal
		bytes.append_array(PackedByteArray([127, 127, 255, 128]))  # tangent
		bytes.append_array(PackedByteArray([127, 255, 127, 128]))  # bitangent
		_put_f32(bytes, 0.25 * i)  # uv0@12
		_put_f32(bytes, 0.5)
		_put_f32(bytes, 0.25 * i)  # uv1@20
		_put_f32(bytes, 0.5)
	_put_u32(bytes, 4)  # bone stream repeated count
	for i: int in range(4):
		_put_u8(bytes, 0)
		_put_u8(bytes, 0)
		_put_u8(bytes, 255)  # slot 2 carries the whole weight
		_put_u8(bytes, 0)
		for slot: int in range(4):
			_put_u8(bytes, 0)  # palette index
	_put_u32(bytes, 1)  # palette flag
	_put_u32(bytes, 4)  # palette count
	_put_u32(bytes, 0)
	_put_u32(bytes, bone_index)  # palette entry 0: the global skeleton bone
	for entry: int in range(17):
		_put_u32(bytes, 0xFFFFFFFF)
	_put_u32(bytes, 6)
	for index: int in QUAD_INDICES:
		_put_u16(bytes, index)
	_put_u32(bytes, 0x89ABCDEF)


func _skinned_rbm_bytes(bone_index: int = 2) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_header(bytes, 1)
	_put_material_prefix(bytes, "ShirtSkinnedBump")
	_put_skinned_block(bytes, bone_index)
	return bytes


func _clips() -> Array:
	return [
		{"name": "mhstd", "bytes": _anim_bytes()},
		{"name": "wk_fwd", "bytes": _anim_bytes()},
	]


# --- character-on-rig tests (need the extension) ---------------------------------

func _rig_with_root() -> Node3D:
	var rig := Node3D.new()
	rig.name = "PlayerRig"
	scene_tree.root.add_child(rig)
	return rig


func _build_character(rig: Node3D) -> Dictionary:
	var game_root := JCGameRoot.new()
	game_root.player_rig = rig
	var result: Dictionary = game_root.build_player_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	game_root.free()
	return result


func test_player_character_on_rig() -> void:
	begin_test("player_character_on_rig")
	if not ClassDB.class_exists("JCCharacterBridge"):
		expect_true(true, "JCCharacterBridge not registered; skipped")
		return
	var rig := _rig_with_root()
	var result: Dictionary = _build_character(rig)
	expect_eq(str(result.get("disposition", "")), "ok", "the character builds on the rig")
	var skeleton: Skeleton3D = rig.get_node_or_null(^"PlayerCharacter") as Skeleton3D
	expect_true(skeleton != null, "the character rides under PlayerRig")
	if skeleton != null:
		expect_true(skeleton.find_bone("attach_right") >= 0, "the rig has the attach bone")
		# The player's name is tree-sanitized (@AnimationPlayer@N until the
		# first rename), so the lookup is BY TYPE, never by name.
		var player: AnimationPlayer = null
		for child: Node in skeleton.get_children():
			if child is AnimationPlayer:
				player = child as AnimationPlayer
				break
		expect_true(player != null, "the AnimationPlayer rides under the skeleton")
	rig.free()


func test_weapon_socket_exists() -> void:
	begin_test("weapon_socket_exists")
	if not ClassDB.class_exists("JCCharacterBridge"):
		expect_true(true, "JCCharacterBridge not registered; skipped")
		return
	var rig := _rig_with_root()
	var result: Dictionary = _build_character(rig)
	expect_eq(str(result.get("disposition", "")), "ok", "the character builds")
	var skeleton: Skeleton3D = rig.get_node_or_null(^"PlayerCharacter") as Skeleton3D
	expect_true(skeleton != null, "the character exists")
	if skeleton != null:
		var socket := skeleton.get_node_or_null(^"WeaponSocket") as BoneAttachment3D
		expect_true(socket != null, "the weapon socket exists on the skeleton")
		if socket != null:
			expect_eq(socket.bone_name, "attach_right", "the socket binds the attach bone")
			expect_true(skeleton.find_bone(socket.bone_name) >= 0,
				"the socket bone exists in the rig")
	rig.free()


func test_weapon_socket_skips_without_a_bone() -> void:
	begin_test("weapon_socket_skips_without_a_bone")
	if not ClassDB.class_exists("JCCharacterBridge"):
		expect_true(true, "JCCharacterBridge not registered; skipped")
		return
	# A rig whose names carry no socket candidate: the socket is skipped with
	# a label, never fabricated on bone 0.
	var bytes := PackedByteArray()
	bytes.append_array("SKL".to_utf8_buffer())
	_put_u32(bytes, 1)
	_put_u32(bytes, 2)
	for index: int in range(2):
		_put_str(bytes, "bone_%d" % index)
		var payload: int = bytes.size()
		bytes.resize(payload + 140)
		_put_i32_at(bytes, payload + 72, index - 1)
	var game_root := JCGameRoot.new()
	var rig := Node3D.new()
	rig.name = "PlayerRig"
	scene_tree.root.add_child(rig)
	game_root.player_rig = rig
	# Bone 0 is in range for the 2-bone rig (the default fixture's bone 2 is
	# not: the palette must index a real bone or the build is rejected).
	var result: Dictionary = game_root.build_player_character(bytes, _clips(),
		_skinned_rbm_bytes(0))
	expect_eq(str(result.get("disposition", "")), "ok", "the character builds")
	var skeleton: Skeleton3D = rig.get_node_or_null(^"PlayerCharacter") as Skeleton3D
	if skeleton != null:
		expect_true(skeleton.get_node_or_null(^"WeaponSocket") == null,
			"no socket without a named hand bone")
		expect_true(str(game_root.player_character_report.get("weapon_socket_bone", "")).is_empty(),
			"the socket report stays unset")
	game_root.free()
	rig.free()


func test_cursor_drive_is_deterministic() -> void:
	begin_test("cursor_drive_is_deterministic")
	if not ClassDB.class_exists("JCCharacterBridge"):
		expect_true(true, "JCCharacterBridge not registered; skipped")
		return
	var rig := _rig_with_root()
	var game_root := JCGameRoot.new()
	game_root.player_rig = rig
	var build: Dictionary = game_root.build_player_character(_skl_bytes(), _clips(), _skinned_rbm_bytes())
	expect_eq(str(build.get("disposition", "")), "ok", "the character builds")
	var bridge: RefCounted = game_root.character_bridge
	expect_true(bridge != null, "the character bridge exists")

	# Two identical cursor streams must end at identical playback positions.
	var positions: Array[float] = []
	for run: int in range(2):
		game_root._applied_anim_state = -1
		for step: int in range(12):
			game_root.apply_anim_cursor({"state": 1, "state_name": "walk",
				"time_in_state": 0.05 * step, "tick": step + 1})
		var report: Dictionary = bridge.playback_position()
		expect_eq(str(report.get("disposition", "")), "ok", "playback reads (run %d)" % run)
		positions.append(float(report.get("position", -1.0)))
	expect_true(absf(positions[0] - positions[1]) < 0.0000001,
		"two identical runs end at the same playback position (%f vs %f)" % [positions[0], positions[1]])
	expect_true(absf(positions[0] - 0.55) < 0.0001,
		"the playback lands on the wrapped cursor time (%f)" % positions[0])

	# A state change restarts the clip (the seek lands on the cursor time).
	game_root.apply_anim_cursor({"state": 0, "state_name": "idle", "time_in_state": 0.1, "tick": 13})
	var idled: Dictionary = bridge.playback_position()
	expect_eq(str(idled.get("disposition", "")), "ok", "playback reads after the restart")
	expect_true(float(idled.get("position", -1.0)) < 0.5,
		"the idle restart seeks back into the clip (%f)" % float(idled.get("position", -1.0)))
	game_root.free()
	rig.free()


func test_build_without_bytes_is_a_labelled_skip() -> void:
	begin_test("build_without_bytes_is_a_labelled_skip")
	var game_root := JCGameRoot.new()
	var rig := _rig_with_root()
	game_root.player_rig = rig
	# No bytes, no content: a structured skip, no nodes, no crash.
	var result: Dictionary = game_root.build_player_character()
	expect_eq(str(result.get("disposition", "")), "skipped", "the build skips")
	expect_true(game_root.player_character == null, "no character node")
	expect_true(rig.get_child_count() == 0, "the rig keeps its empty structure")
	game_root.queue_free()
	rig.free()
