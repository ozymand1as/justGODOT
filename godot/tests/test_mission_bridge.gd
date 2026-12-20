extends "res://tests/test_case.gd"

## W5.3 mission bridge surface tests: the new WorldCommand payload fields
## (has_position / position / enabled) and the newly handled token classes
## surface through JCMissionBridge Dictionaries. Synthetic Raw Property bytes
## only — no install root, no corpus, no wall clock. The suite needs the native
## extension (ClassDB classes); without it every test returns early.

const MISSION_CLASS_ID := 4019264788          # 0xEF911D14
const MISSION_DISPLAY_ID := 3103512718        # 0xB8FBD88E
const MISSION_TRANSFORM_ID := 181071793       # 0x0ACAEFB1 (Matrix4x3)
const MISSION_TELEPORT_EVENTS_ID := 0x52A130EB
const MISSION_START_ENABLED_ID := 0xEE2CC81D
const MISSION_TIMER_START_BY_NAME_ID := 0xFF09AF02
const MISSION_TIMER_FIRE_ID := 0x2B42CEE8
const MISSION_TIMER_DELAY_ID := 0xEB84C689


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
	var packed := PackedFloat32Array([value])
	bytes.append_array(packed.to_byte_array())


func _mission_var_string(text: String) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 3) # variant type 3: u16 length + bytes
	_put_u16(bytes, text.length())
	bytes.append_array(text.to_ascii_buffer())
	return bytes


func _mission_var_i32(value: int) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 1) # variant type 1: i32
	_put_u32(bytes, value)
	return bytes


func _mission_var_f32(value: float) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 2) # variant type 2: f32
	_put_f32(bytes, value)
	return bytes


func _mission_var_matrix4x3(position: Vector3) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 8) # variant type 8: Matrix4x3 (12 floats)
	for index in range(12):
		var value := 0.0
		if index == 0 or index == 4 or index == 8:
			value = 1.0 # identity rows
		elif index == 9:
			value = position.x
		elif index == 10:
			value = position.y
		elif index == 11:
			value = position.z
		_put_f32(bytes, value)
	return bytes


func _mission_field(id: int, variant: PackedByteArray) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u32(bytes, id)
	bytes.append_array(variant)
	return bytes


func _mission_root(fields: Array) -> PackedByteArray:
	var inner := PackedByteArray()
	_put_u8(inner, 1) # section_count
	_put_u16(inner, 5) # type 5: hashed variants
	_put_u16(inner, fields.size())
	for field: PackedByteArray in fields:
		inner.append_array(field)
	var outer := PackedByteArray()
	_put_u8(outer, 1) # section_count
	_put_u16(outer, 4) # type 4: hashed children
	_put_u16(outer, 1)
	_put_u32(outer, 0x1FF2AF9A)
	outer.append_array(inner)
	return outer


## A CTeleport with a decoded position plus a CTimerObject started by name.
func _w53_mission_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CTeleport")),
		_mission_field(MISSION_DISPLAY_ID, _mission_var_string("Start")),
		_mission_field(MISSION_TRANSFORM_ID, _mission_var_matrix4x3(Vector3(10, 20, 30))),
		_mission_field(MISSION_TELEPORT_EVENTS_ID, _mission_var_string("tp_go")),
		_mission_field(MISSION_START_ENABLED_ID, _mission_var_i32(1)),
	]))
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CTimerObject")),
		_mission_field(MISSION_TIMER_START_BY_NAME_ID, _mission_var_string("timer_go")),
		_mission_field(MISSION_TIMER_FIRE_ID, _mission_var_string("timer_fired")),
		_mission_field(MISSION_TIMER_DELAY_ID, _mission_var_f32(0.5)),
	]))
	return bytes


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCMissionBridge"):
		return null
	return ClassDB.instantiate("JCMissionBridge") as RefCounted


func _process(bridge: RefCounted, text: String) -> Array:
	return bridge.process_token({"text": text, "origin": "", "sequence": 0, "tick": 0})


func test_teleport_command_carries_decoded_position() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var loaded: Dictionary = bridge.load_mission(_w53_mission_bytes())
	expect_eq(str(loaded.get("disposition", "")), "ok", "mission loads")
	var commands: Array = _process(bridge, "tp_go")
	expect_eq(commands.size(), 1, "teleport emits one command")
	var command: Dictionary = commands[0]
	expect_eq(str(command.get("kind", "")), "teleport", "kind is teleport")
	expect_true(bool(command.get("has_position", false)), "has_position is true")
	expect_true((command.get("position", Vector3()) as Vector3).is_equal_approx(Vector3(10, 20, 30)),
			"position carries the decoded translation")
	expect_true(bool(command.get("enabled", false)), "enabled is true")
	# One-shot: the repeated event is handled, never re-applied.
	expect_eq(_process(bridge, "tp_go").size(), 0, "teleport is one-shot")


func test_timer_start_by_name_and_unknown_retention() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.load_mission(_w53_mission_bytes())
	expect_eq(_process(bridge, "timer_go").size(), 0, "start-by-name starts the timer")
	var unhandled_before: Dictionary = bridge.unhandled_report()
	expect_eq((unhandled_before.get("tokens", []) as Array).size(), 0,
			"start-by-name is handled, not unhandled")
	# 0.5 s at 120 Hz: the fire token chains at tick 60 and is retained.
	expect_eq(bridge.advance(60).size(), 0, "timer fire emits no command here")
	var report: Dictionary = bridge.unhandled_report()
	var tokens: Array = report.get("tokens", [])
	expect_eq(tokens.size(), 1, "the fire token is retained once")
	expect_eq(str((tokens[0] as Dictionary).get("text", "")), "timer_fired",
			"retained token is verbatim")
	expect_eq(str((tokens[0] as Dictionary).get("system", "")), "unknown",
			"unmatched tokens stay system unknown")


func test_global_hud_token_surfaces_enabled_flag() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.load_mission(_w53_mission_bytes())
	var hidden: Array = _process(bridge, "hide_hud")
	expect_eq(hidden.size(), 1, "hide_hud emits show_hud")
	var command: Dictionary = hidden[0]
	expect_eq(str(command.get("kind", "")), "show_hud", "kind is show_hud")
	expect_false(bool(command.get("enabled", true)), "enabled is false for hide_hud")
	# Idempotent: already hidden, no re-emit.
	expect_eq(_process(bridge, "hide_hud").size(), 0, "hide_hud is idempotent")
	var shown: Array = _process(bridge, "show_hud")
	expect_eq(shown.size(), 1, "show_hud re-emits on change")
	expect_true(bool((shown[0] as Dictionary).get("enabled", false)), "enabled is true")


func test_bridge_determinism() -> void:
	var first := _bridge_or_skip()
	var second := _bridge_or_skip()
	if first == null or second == null:
		return
	var logs: Array = []
	for bridge: RefCounted in [first, second]:
		bridge.load_mission(_w53_mission_bytes())
		var log: Array = []
		log.append_array(_process(bridge, "tp_go"))
		log.append_array(_process(bridge, "timer_go"))
		log.append_array(bridge.advance(60))
		log.append_array(_process(bridge, "hide_hud"))
		log.append_array(_process(bridge, "bogus"))
		logs.append([log, bridge.state_hash()])
	expect_eq(logs[0], logs[1], "identical sequences produce identical logs and hashes")


## W5.5: the objective HUD surface and the mission CSV text table. The VM
## stays the source of truth; the HUD is a derived read-out (inert before any
## objective exists) and mission.complete is a one-way latch.
func test_objective_hud_shape_and_text_table() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var loaded: Dictionary = bridge.load_mission(_w53_mission_bytes())
	expect_eq(str(loaded.get("disposition", "")), "ok", "mission loads")
	var csv := PackedByteArray("#D#objective_m01_1_a#D#,#D#Meet with Sheldon#D#\n".to_utf8_buffer())
	var text_result: Dictionary = bridge.load_mission_text(csv)
	expect_eq(str(text_result.get("disposition", "")), "ok", "text table loads")
	expect_eq(int(text_result.get("entries", 0)), 1, "one CSV row decoded")
	var hud: Dictionary = bridge.objective_hud()
	for key: String in ["active", "outcome", "outcome_name", "complete_requested", "complete",
			"objective_key", "objective_text", "objectives_active", "objectives_satisfied",
			"objectives", "markers", "counters", "movies"]:
		expect_true(hud.has(key), "objective HUD carries %s" % key)
	expect_eq(str(hud.get("outcome_name", "")), "playing", "outcome starts playing")
	expect_eq(bool(hud.get("complete", true)), false, "mission starts incomplete")
	expect_eq((hud.get("objectives", []) as Array).size(), 0, "no objectives before an add")
	expect_false(bridge.mission_complete(), "mission.complete is false")
