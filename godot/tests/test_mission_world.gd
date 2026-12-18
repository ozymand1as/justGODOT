extends "res://tests/test_case.gd"

## Tests for the W1.4/W1.6 mission world + spawn orchestration surface
## (docs/playability-plan.md): the JCGameBridge build_mission_world /
## realize_pending_spawns API shape and their no-content / no-spawn-path
## error paths, and the JCGameContent blo_inventory closed state. Synthetic
## payloads only — no install root, no corpus, no wall clock. The synthetic
## scene-graph assembly (build_mission_world_scene with .blo/.cgd fixtures)
## lives in the extension smoke test (tests/cpp/extension_smoke/smoke.gd),
## where the fixture builders already exist.
##
## The suite needs the native extension (ClassDB classes). When it is not
## loaded (a bare CI checkout), every test returns early: the pure-GDScript
## skeleton stays testable without the binary (run_tests.gd contract).

const MISSION_CLASS_ID := 4019264788            # 0xEF91 1D14 (class)
const MISSION_OBJECTIVE_KEY_ID := 2804470155    # 0xA728 D18B


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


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


func _mission_var_string(text: String) -> PackedByteArray:
	var bytes := PackedByteArray()
	_put_u8(bytes, 3) # variant type 3: u16 length + bytes
	_put_u16(bytes, text.length())
	bytes.append_array(text.to_ascii_buffer())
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


## One synthetic mission with a single CObjective root (the smallest shape
## the reader, the session and the flow accept).
func _synthetic_mission_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CObjective")),
		_mission_field(MISSION_OBJECTIVE_KEY_ID, _mission_var_string("test_key")),
	]))
	return bytes


func test_class_is_registered() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return # extension not loaded; nothing to test
	expect_true(true, "JCGameBridge is registered in ClassDB")
	var bridge := _bridge_or_skip()
	expect_true(bridge.has_method("build_mission_world"), "build_mission_world is bound")
	expect_true(bridge.has_method("realize_pending_spawns"), "realize_pending_spawns is bound")
	if ClassDB.class_exists("JCGameContent"):
		var content := ClassDB.instantiate("JCGameContent") as RefCounted
		expect_true(content.has_method("blo_inventory"), "blo_inventory is bound")


func test_build_mission_world_rejections() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# Before boot: a structured rejection (never a crash).
	var before_boot: Dictionary = bridge.build_mission_world("test")
	expect_eq(before_boot.get("disposition", ""), "error", "build before boot is rejected")
	# After boot: empty id, unknown id and the no-content path are all
	# structured errors with the documented fixed field shape.
	bridge.boot("")
	var empty_id: Dictionary = bridge.build_mission_world("")
	expect_eq(empty_id.get("disposition", ""), "error", "empty mission id is rejected")
	expect_eq((empty_id.get("error", {}) as Dictionary).get("code", ""), "invalid_argument",
			"empty id is invalid_argument")
	var unknown: Dictionary = bridge.build_mission_world("no_such_mission")
	expect_eq(unknown.get("disposition", ""), "error", "unknown mission id is rejected")
	expect_eq((unknown.get("error", {}) as Dictionary).get("code", ""), "out_of_range",
			"unknown id is out_of_range")
	bridge.register_mission("test", _synthetic_mission_bytes())
	bridge.menu_action("boot_complete")
	# The mission is registered but no content service is open (boot("")
	# skips it): a structured invalid_argument naming the content service.
	var no_content: Dictionary = bridge.build_mission_world("test")
	expect_eq(no_content.get("disposition", ""), "error", "no-content build is rejected")
	expect_eq((no_content.get("error", {}) as Dictionary).get("code", ""), "invalid_argument",
			"no-content build is invalid_argument")
	expect_true(str((no_content.get("error", {}) as Dictionary).get("reason", ""))
			.find("content service") >= 0, "no-content reason names the content service")
	# The fixed field shape survives the error path.
	for key: String in ["disposition", "provenance", "flow", "mapping_report", "root", "plan",
			"scene_hash", "spawn_points", "terrain", "skips", "seams", "error"]:
		expect_true(no_content.has(key), "build result carries %s" % key)


func test_realize_pending_spawns_paths() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# Before boot: a structured rejection.
	var before_boot: Dictionary = bridge.realize_pending_spawns()
	expect_eq(before_boot.get("disposition", ""), "error", "realize before boot is rejected")
	# Booted without a mission: no spawn report exists — a labelled skip
	# (never an error, never a crash) with the fixed field shape.
	bridge.boot("")
	var no_mission: Dictionary = bridge.realize_pending_spawns()
	expect_eq(no_mission.get("disposition", ""), "skipped", "realize without a mission skips")
	expect_true(not str(no_mission.get("reason", "")).is_empty(),
			"realize skip carries a reason")
	for key: String in ["disposition", "flow", "tick", "report_total", "realized_before",
			"realized_new", "spawned_count", "skipped_count", "node_count", "error_count",
			"outcomes", "reason", "error"]:
		expect_true(no_mission.has(key), "realize result carries %s" % key)
	# After a mission start without an attached resolver: still no spawn
	# path — the same labelled skip (the session collects no report).
	bridge.register_mission("test", _synthetic_mission_bytes())
	bridge.menu_action("boot_complete")
	var started: Dictionary = bridge.start_mission("test")
	expect_eq(started.get("disposition", ""), "ok", "mission starts without a resolver")
	var with_mission: Dictionary = bridge.realize_pending_spawns()
	expect_eq(with_mission.get("disposition", ""), "skipped",
			"realize without a spawn path skips")
	expect_eq(int(with_mission.get("report_total", -1)), 0, "no report entries exist")
	# The skip is idempotent: repeating the call changes nothing.
	var again: Dictionary = bridge.realize_pending_spawns()
	expect_eq(again.get("disposition", ""), "skipped", "realize skip is idempotent")


func test_blo_inventory_closed_state() -> void:
	if not ClassDB.class_exists("JCGameContent"):
		return
	var content := ClassDB.instantiate("JCGameContent") as RefCounted
	# Closed state: a structured not-open error (never fabricated names).
	var closed: Dictionary = content.blo_inventory()
	expect_eq(closed.get("disposition", ""), "error", "closed blo_inventory is an error")
	expect_eq((closed.get("error", {}) as Dictionary).get("code", ""), "unsupported",
			"closed blo_inventory is unsupported")
	expect_eq(int(closed.get("count", -1)), 0, "closed blo_inventory count is zero")
	# A bogus root is rejected without ever falling back to the environment.
	var bogus: Dictionary = content.open("/definitely/not/an/install/root")
	expect_eq(bogus.get("disposition", ""), "error", "bogus root is rejected")
	var still_closed: Dictionary = content.blo_inventory()
	expect_eq(still_closed.get("disposition", ""), "error",
			"failed open keeps the closed state")


func test_game_root_mission_world_guarded() -> void:
	# The game_root composition root keeps the mission world guarded: without
	# the bridge (extension unloaded) build_mission_world/begin_mission are
	# structured failures, never crashes.
	var game_root_script: GDScript = load("res://scripts/game_root.gd")
	if game_root_script == null:
		return
	var root: Node = game_root_script.new()
	if root == null:
		return
	# No initialize() -> no bridge: the guarded paths return a failure.
	var built: Dictionary = root.build_mission_world("test")
	expect_eq(built.get("disposition", ""), "error", "build without a bridge fails softly")
	var began: Dictionary = root.begin_mission("test")
	expect_eq(began.get("disposition", ""), "error", "begin without a bridge fails softly")
	root.shutdown()
	root.free()
