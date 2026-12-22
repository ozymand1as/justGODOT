extends "res://tests/test_case.gd"

## Tests for the native JCGameBridge (playability plan W0.2/W0.4/W0.5): boot,
## flow gating, mission start (bytes path), quantized stepping, snapshot/
## state_hash, menu actions, the not-wired save-slot surface and the replay
## pack/unpack round trip. Synthetic payloads only — no install root, no
## corpus, no wall clock.
##
## The suite needs the native extension (ClassDB class JCGameBridge). When it
## is not loaded (a bare CI checkout), every test returns early: the pure-GDScript
## skeleton stays testable without the binary (run_tests.gd contract).

const MISSION_CLASS_ID := 4019264788            # 0xEF91 1D14 (class)
const MISSION_OBJECTIVE_KEY_ID := 2804470155    # 0xA728 D18B


## Minimal CSW2 bank for the W10 mission-audio mapping test: one mono
## descriptor at `slot` with `data_bytes` of deterministic payload.
func _audio_sab(slot: int, rate: int, data_bytes: int) -> PackedByteArray:
	var alignment := 32
	var blocks: int = maxi(1, int(ceil(float(data_bytes) / float(alignment))))
	var bytes := PackedByteArray()
	bytes.append_array("CSW2".to_ascii_buffer())
	for value in [0x02000010, 1, alignment, blocks, slot, 1, 1, rate, data_bytes, 0, 0, 0]:
		_put_u32(bytes, value)
	for i in blocks * alignment:
		bytes.append((i * 5 + 1) & 0xFF if i < data_bytes else 0)
	return bytes


## Minimal CTF2 file: one plain sound object named `sob_name` referencing
## `slot`/`sample` (the W10.4 name-resolution fixture).
func _audio_sob(sob_name: String, slot: int, sample: int) -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("CTF2".to_ascii_buffer())
	for value in [0x02000101, 1, 9, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0]:
		_put_u32(bytes, value)
	for value in [0, slot, sample, 0, 0, 0, 0]:
		_put_u32(bytes, value)
	_put_u32(bytes, 0)
	_put_u32(bytes, sob_name.length())
	bytes.append_array(sob_name.to_ascii_buffer())
	return bytes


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


## One synthetic mission with a single CObjective root (the smoke fixture's
## smallest shape): enough for the reader, the session and the flow.
func _synthetic_mission_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CObjective")),
		_mission_field(MISSION_OBJECTIVE_KEY_ID, _mission_var_string("test_key")),
	]))
	return bytes


## One synthetic converted-movie metadata.json (schema version 1): 247 frames
## @ 2997/100, one audio track. Matches the fmv_manifest.hpp contract.
func _movie_manifest_json() -> String:
	return JSON.stringify({
		"schema_version": 1,
		"source_path": "PC/FMV/M01Intro.bik",
		"source_hash": "0x0123456789abcdef",
		"frame_width": 1280,
		"frame_height": 720,
		"frame_count": 247,
		"fps_num": 2997,
		"fps_den": 100,
		"duration_seconds": 247.0 * 100.0 / 2997.0,
		"video_output_name": "video.webm",
		"video_size": 4096,
		"video_content_hash": "0x00000000000000aa",
		"ffmpeg_version": "ffmpeg version synthetic",
		"audio_tracks": [{
			"source_index": 1,
			"output_name": "audio-1.wav",
			"sample_rate": 48000,
			"channels": 2,
			"size": 128,
			"content_hash": "0x00000000000000bb",
		}],
	}) + "\n"


## One synthetic mission with a CGuiFMVObject row (play/stop/skip tokens).
func _movie_mission_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array(_mission_root([
		_mission_field(MISSION_CLASS_ID, _mission_var_string("CGuiFMVObject")),
		_mission_field(0xA21112EE, _mission_var_string("mv_play")),
		_mission_field(0x334CECAC, _mission_var_string("mv_stop")),
		_mission_field(0x884ED8BB, _mission_var_string("mv_skip")),
	]))
	return bytes


func test_fmv_manifest_and_timing_helpers() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var summary: Dictionary = bridge.fmv_manifest_summary(_movie_manifest_json())
	expect_eq(summary.get("disposition", ""), "ok", "synthetic metadata.json parses")
	var manifest: Dictionary = summary.get("manifest", {})
	expect_eq(int(manifest.get("frame_count", 0)), 247, "manifest frame count")
	expect_eq(int(manifest.get("mission_steps", 0)), 989, "manifest mission steps")
	expect_eq((manifest.get("audio_tracks", []) as Array).size(), 1, "full track mapping")
	expect_ne(int(manifest.get("canonical_hash", 0)), 0, "canonical manifest hash")
	# The timing helpers are the fmv_manifest.hpp contract values.
	expect_eq(bridge.fmv_mission_steps(82.416), 9890, "M01Intro mission span")
	expect_eq(bridge.fmv_mission_steps(52.152), 6258, "M01Outro mission span")
	expect_eq(bridge.fmv_mission_steps(-5.0), 0, "negative duration clamps to 0")
	var due: float = bridge.fmv_frame_due_wall_time(123, 2997, 100, 5.0)
	expect_true(absf(due - (5.0 + 123.0 * 100.0 / 2997.0)) < 0.0001, "frame due wall time")
	var cursor: Dictionary = bridge.fmv_decode_next(0, 2)
	expect_eq(int(cursor.get("frames_decoded", 0)), 1, "cursor decodes one frame")
	expect_false(bool(cursor.get("finished", true)), "cursor not finished yet")
	cursor = bridge.fmv_decode_next(1, 2)
	expect_eq(int(cursor.get("frames_decoded", 0)), 2, "cursor reaches the count")
	expect_true(bool(cursor.get("finished", false)), "cursor latches finished")
	cursor = bridge.fmv_decode_next(2, 2)
	expect_eq(int(cursor.get("frames_decoded", 0)), 2, "finished cursor never wraps")
	# Malformed metadata is a structured error with an empty manifest.
	var rejected: Dictionary = bridge.fmv_manifest_summary("{}")
	expect_eq(rejected.get("disposition", ""), "error", "invalid metadata is rejected")
	expect_false((rejected.get("error", {}) as Dictionary).is_empty(), "error is structured")


func test_movie_state_and_finish_edges() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var inactive: Dictionary = bridge.movie_state()
	expect_eq(inactive.get("disposition", ""), "inactive", "no mission -> inactive state")
	expect_eq(int(inactive.get("queued", -1)), 0, "zeroed lifecycle counters")
	var bare_finish: Dictionary = bridge.movie_finish(false)
	expect_eq(bare_finish.get("disposition", ""), "error", "no mission -> structured error")
	expect_false(bool(bare_finish.get("found", true)), "nothing was playing")
	bridge.menu_action("boot_complete")
	bridge.register_mission("movie", _movie_mission_bytes())
	expect_eq(bridge.start_mission("movie").get("disposition", ""), "ok", "movie mission starts")
	bridge.menu_action("loading_complete")
	var state: Dictionary = bridge.movie_state()
	expect_eq(state.get("disposition", ""), "ok", "mission movie state is observable")
	expect_eq((state.get("rows", []) as Array).size(), 1, "one CGuiFMVObject row")
	# No play token was fed: ending is an idempotent ok no-op, not an error.
	var noop: Dictionary = bridge.movie_finish(true)
	expect_eq(noop.get("disposition", ""), "ok", "no playing row is an ok no-op")
	expect_false(bool(noop.get("found", true)), "the no-op reports found=false")
	expect_eq(String(noop.get("token", "x")), "", "no token is invented")


func test_class_is_registered() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return # extension not loaded; nothing to test
	expect_true(true, "JCGameBridge is registered in ClassDB")


func test_boot_without_install_root() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.boot("")
	expect_eq(result.get("disposition", ""), "ok", "boot succeeds without an install root")
	expect_eq(result.get("flow", ""), "boot", "boot leaves the flow at boot")
	expect_eq(bridge.booted(), true, "boot marks the bridge booted")
	expect_eq(bridge.flow_state(), "boot", "flow_state reports boot")
	# A second boot is rejected (nothing is reset underneath).
	var again: Dictionary = bridge.boot("")
	expect_eq(again.get("disposition", ""), "error", "second boot is rejected")


func test_step_without_mission_is_safe() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	# Boot state rejects stepping (flow gating, W0.6 / session test 9).
	var rejected: Dictionary = bridge.step_input({})
	expect_eq(rejected.get("disposition", ""), "error", "step is rejected in the boot state")
	# The flow reaches Playing without any mission through menu actions.
	expect_eq(bridge.menu_action("boot_complete").get("flow", ""), "front_end", "boot_complete")
	expect_eq(bridge.menu_action("start_loading").get("flow", ""), "loading", "start_loading")
	var loading_step: Dictionary = bridge.step_input({})
	expect_eq(loading_step.get("disposition", ""), "error", "step is rejected while loading")
	expect_eq(bridge.menu_action("loading_complete").get("flow", ""), "playing", "loading_complete")
	# Stepping without a mission is safe: the tick advances, no crash.
	var last: Dictionary = {}
	for _index: int in range(10):
		var stepped: Dictionary = bridge.step_input({})
		expect_eq(stepped.get("disposition", ""), "ok", "step succeeds in playing without a mission")
		last = stepped.get("snapshot", {})
	expect_eq(last.get("tick", 0), 10, "snapshot tick after 10 steps")
	expect_eq(last.get("mission_active", true), false, "no mission is active")
	expect_ne(last.get("state_hash", 0), 0, "state hash is nonzero after steps")
	expect_eq(bridge.state_hash(), last.get("state_hash", 0), "bridge state_hash matches the snapshot")


func test_snapshot_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# Before boot: a zeroed snapshot with empty flow (never a crash).
	var fresh: Dictionary = bridge.snapshot()
	expect_eq(fresh.get("tick", -1), 0, "fresh snapshot tick is zero")
	expect_eq(fresh.get("flow", "x"), "", "fresh snapshot flow is empty")
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	for key: String in ["tick", "flow", "substates", "player", "mission_active", "mission_state_hash",
			"objectives_active", "objectives_satisfied", "current_objective_key", "actors",
			"chunk_live", "checkpoints_served", "state_hash"]:
		expect_true(snap.has(key), "snapshot carries %s" % key)
	var player: Dictionary = snap.get("player", {})
	expect_eq((player.get("position", []) as Array).size(), 3, "player position is a triple")
	expect_eq((player.get("velocity", []) as Array).size(), 3, "player velocity is a triple")


## W6.5/W6.6: the projectile and ragdoll read-outs ride the snapshot as their
## own blocks (rows are Arrays, the state hashes are ints).
func test_snapshot_projectile_ragdoll_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("projectiles"), "snapshot carries the W6.5 projectile block")
	expect_true(snap.has("ragdolls"), "snapshot carries the W6.6 ragdoll block")
	var projectiles: Dictionary = snap.get("projectiles", {})
	for key: String in ["live", "next_id", "grenades_enabled", "spawned", "refused", "impacts",
			"explosions", "expired", "last_impact_effect", "last_impact_sound_id", "rows",
			"state_hash"]:
		expect_true(projectiles.has(key), "projectile block carries %s" % key)
	expect_true(projectiles.get("rows", null) is Array, "projectile rows are an Array")
	var ragdolls: Dictionary = snap.get("ragdolls", {})
	for key: String in ["count", "active", "rows", "state_hash"]:
		expect_true(ragdolls.has(key), "ragdoll block carries %s" % key)
	expect_true(ragdolls.get("rows", null) is Array, "ragdoll rows are an Array")


## W7.4: the mounted-gun read-out rides the vehicle block (aim, recoil, fire
## census, weapon and presentation ids) with inert defaults before a mount.
func test_snapshot_mounted_gun_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("vehicle"), "snapshot carries the W7 vehicle block")
	var vehicle: Dictionary = snap.get("vehicle", {})
	for key: String in ["mounted", "seat_kind", "seat_kind_name", "gun_available",
			"gun_entered", "gun_yaw", "gun_pitch", "gun_recoil", "gun_muzzle",
			"gun_forward", "gun_shots", "gun_cooldown_ticks", "gun_ammo",
			"gun_weapon_id", "gun_weapon_name", "gun_muzzle_effect",
			"gun_fire_sound_id", "gun_impact_effect", "gun_impact_sound_id",
			"gun_impact_material", "gun_impact_material_name", "gunner_pelvis_height",
			"state_hash"]:
		expect_true(vehicle.has(key), "vehicle block carries %s" % key)
	expect_eq(bool(vehicle.get("mounted", true)), false, "inert before a mount")
	expect_eq(bool(vehicle.get("gun_entered", true)), false, "gun not entered")
	expect_eq(int(vehicle.get("gun_shots", -1)), 0, "no shots before a mount")
	expect_eq(int(vehicle.get("gun_weapon_id", 0)), -1, "no mounted weapon before a mount")
	expect_eq(str(vehicle.get("gun_impact_material_name", "")), "unknown",
		"no impact material before a shot")
	expect_true(vehicle.get("gun_muzzle", null) is Array, "muzzle is a float triple")
	expect_eq((vehicle.get("gun_muzzle", []) as Array).size(), 3, "muzzle has three axes")


## W7.5: the vehicle route autopilot read-out rides the snapshot under
## "vehicle_route" with inert defaults before a route exists.
func test_snapshot_vehicle_route_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("vehicle_route"), "snapshot carries the W7.5 route block")
	var route: Dictionary = snap.get("vehicle_route", {})
	for key: String in ["active", "completed", "spawn_index", "waypoint", "waypoints",
			"retries", "recoveries", "waypoint_skips", "stuck_count", "reversing",
			"recovery_exhausted", "recovery_climb", "target", "distance",
			"heading_error", "target_speed", "input", "ticks", "trace_hash",
			"plan_hash", "plan_retry_tier", "completions", "state_hash"]:
		expect_true(route.has(key), "vehicle_route block carries %s" % key)
	expect_eq(bool(route.get("active", true)), false, "inert before a route")
	expect_eq(int(route.get("waypoint", -1)), 0, "waypoint starts at zero")
	expect_eq(int(route.get("spawn_index", 0)), -1, "no route vehicle")
	expect_true(route.get("target", null) is Array, "target is a float triple")
	expect_eq((route.get("target", []) as Array).size(), 3, "target has three axes")
	var input: Dictionary = route.get("input", {})
	for key: String in ["throttle", "steering", "brake", "handbrake"]:
		expect_true(input.has(key), "route input carries %s" % key)


## W8.1: the floating-body read-out rides the snapshot under "floating_bodies"
## with inert defaults before a floating vehicle exists; rows are an Array.
func test_snapshot_floating_body_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("floating_bodies"), "snapshot carries the W8.1 floating block")
	var floating: Dictionary = snap.get("floating_bodies", {})
	for key: String in ["count", "active", "rows", "state_hash"]:
		expect_true(floating.has(key), "floating_bodies block carries %s" % key)
	expect_true(floating.get("rows", null) is Array, "floating rows are an Array")
	expect_eq(int(floating.get("count", -1)), 0, "no floating body before one is configured")
	expect_eq(int(floating.get("active", -1)), 0, "no active floating body")
	expect_ne(int(floating.get("state_hash", 0)), 0, "the empty aggregate hash is stable, not zero")


## W5.4: the sequencer read-outs ride the snapshot under "sequence"; before a
## mission starts every flag is inert (the presentation driver reads this).
func test_snapshot_sequence_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("sequence"), "snapshot carries the W5.4 sequence block")
	var sequence: Dictionary = snap.get("sequence", {})
	expect_eq(bool(sequence.get("active", true)), false, "no sequence is active before a mission")
	expect_eq(int(sequence.get("entry_index", -1)), 0, "entry index starts at zero")
	expect_eq(int(sequence.get("tick", -1)), 0, "sequence tick starts at zero")
	var camera: Dictionary = sequence.get("camera", {})
	expect_eq(bool(camera.get("valid", true)), false, "no camera override is active")
	expect_eq((camera.get("matrix", PackedFloat32Array()) as PackedFloat32Array).size(), 0,
		"no camera matrix without an active camera")
	var fade: Dictionary = sequence.get("fade", {})
	expect_eq(bool(fade.get("active", true)), false, "no fade is active")
	expect_eq(float(fade.get("alpha", -1.0)), 0.0, "fade alpha starts clear")


func test_mission_start_paths() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	# An unknown id is a structured miss — never fabricated.
	var miss: Dictionary = bridge.start_mission("no_such_mission")
	expect_eq(miss.get("disposition", ""), "error", "unknown mission id is rejected")
	expect_eq((miss.get("error", {}) as Dictionary).get("code", ""), "out_of_range", "miss is out_of_range")
	# Registration rejects empty ids, duplicates and malformed payloads.
	expect_eq(bridge.register_mission("", _synthetic_mission_bytes()).get("disposition", ""), "error",
			"empty mission id is rejected")
	expect_eq(bridge.register_mission("bad", PackedByteArray([0xFF, 0x00, 0x01])).get("disposition", ""),
			"error", "malformed payload is rejected")
	expect_eq(bridge.register_mission("test", _synthetic_mission_bytes()).get("disposition", ""), "ok",
			"valid payload registers")
	expect_eq(bridge.register_mission("test", _synthetic_mission_bytes()).get("disposition", ""), "error",
			"duplicate mission id is rejected")
	# Start before FrontEnd is rejected (flow gating).
	expect_eq(bridge.start_mission("test").get("disposition", ""), "error", "start is rejected in boot state")
	bridge.menu_action("boot_complete")
	var started: Dictionary = bridge.start_mission("test")
	expect_eq(started.get("disposition", ""), "ok", "registered mission starts")
	expect_eq(started.get("flow", ""), "loading", "start moves to loading")
	# The bytes path parses and starts too (a fresh bridge: one session per instance).
	var bytes_bridge := _bridge_or_skip()
	bytes_bridge.boot("")
	bytes_bridge.menu_action("boot_complete")
	var from_bytes: Dictionary = bytes_bridge.start_mission_bytes(_synthetic_mission_bytes())
	expect_eq(from_bytes.get("disposition", ""), "ok", "mission bytes start")
	expect_eq(from_bytes.get("flow", ""), "loading", "bytes start moves to loading")
	var bad_bytes: Dictionary = bytes_bridge.start_mission_bytes(PackedByteArray([0xFF]))
	expect_eq(bad_bytes.get("disposition", ""), "error", "malformed bytes are rejected")


func test_mission_audio_mappings_register_from_loaded_sobs() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# W10.4: loaded `.sob` objects become name-resolved mappings at mission
	# start, so a mission's play_audio/start_music subjects need no slot table.
	expect_eq(bridge.audio_inject_bank("t.sab", _audio_sab(3, 22050, 64)).get("disposition", ""),
		"ok", "synthetic .sab injects")
	expect_eq(bridge.audio_inject_bank("t.sob", _audio_sob("mission_sheldon_m01_39", 3, 0))
		.get("disposition", ""), "ok", "synthetic .sob injects")
	bridge.boot("")
	bridge.menu_action("boot_complete")
	bridge.register_mission("test", _synthetic_mission_bytes())
	expect_eq(bridge.start_mission("test").get("disposition", ""), "ok", "mission starts")
	var state: Dictionary = bridge.audio_state()
	expect_eq(int(state.get("mappings_registered", 0)), 1,
		"one playable sob object registered as a name mapping")
	bridge.menu_action("loading_complete")
	var played: Dictionary = bridge.audio_play({"name": "mission_sheldon_m01_39"})
	expect_eq(played.get("disposition", ""), "ok", "the mission sound resolves by name")
	expect_eq(played.get("sound_name", ""), "mission_sheldon_m01_39", "the sob name is kept")


func test_menu_actions() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	# Unknown and empty actions are structured rejections.
	expect_eq(bridge.menu_action("").get("disposition", ""), "error", "empty action is rejected")
	expect_eq(bridge.menu_action("jump").get("disposition", ""), "error", "unknown action is rejected")
	# The full documented round trip: Boot -> FrontEnd -> Loading -> Playing ->
	# Complete -> FrontEnd (W0.6).
	bridge.menu_action("boot_complete")
	bridge.menu_action("start_loading")
	bridge.menu_action("loading_complete")
	expect_eq(bridge.menu_action("mission_complete").get("flow", ""), "complete", "mission_complete")
	expect_eq(bridge.menu_action("to_front_end").get("flow", ""), "front_end", "to_front_end")
	# A state that does not accept the event forwards the session rejection.
	expect_eq(bridge.menu_action("mission_complete").get("disposition", ""), "error",
			"front_end rejects mission_complete")


func test_save_slots_round_trip_through_a_temp_directory() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	# Unconfigured: a named error, never a fabricated listing.
	var unconfigured: Dictionary = bridge.list_slots()
	expect_eq(unconfigured.get("disposition", ""), "error", "list without a directory errors")
	expect_eq((unconfigured.get("error", {}) as Dictionary).get("reason", ""),
			"list_slots: save_directory_not_configured", "the reason names the missing directory")
	var dir: String = create_temp_dir("game_bridge_slots")
	if dir.is_empty():
		return
	var configured: Dictionary = bridge.configure_save_directory(dir)
	expect_eq(configured.get("disposition", ""), "ok", "configuring the slot directory succeeds")
	expect_eq(bridge.save_directory(), dir, "the bridge reports its slot home")
	var empty: Dictionary = bridge.list_slots()
	expect_eq(empty.get("disposition", ""), "ok", "an empty directory lists ok")
	expect_eq((empty.get("slots", []) as Array).size(), 0, "no fabricated slots")
	# Save the booted session (no mission needed: the session record alone).
	var saved: Dictionary = bridge.save_slot(2, "Manual")
	expect_eq(saved.get("disposition", ""), "ok", "save_slot writes the session state")
	var metadata: Dictionary = saved.get("metadata", {})
	expect_eq(int(metadata.get("slot", -1)), 2, "the saved metadata carries the slot")
	expect_eq(str(metadata.get("label", "")), "Manual", "the caller label is kept")
	var listing: Dictionary = bridge.list_slots()
	var rows: Array = listing.get("slots", [])
	expect_eq(rows.size(), 1, "the saved slot is listed")
	if rows.size() == 1:
		expect_eq(int((rows[0] as Dictionary).get("slot", -1)), 2, "listed by ascending index")
	# Load the slot back into the session.
	var loaded: Dictionary = bridge.load_slot(2)
	expect_eq(loaded.get("disposition", ""), "ok", "load_slot restores through the gate")
	expect_true(int(loaded.get("records", 0)) > 0, "at least the session record applied")
	# Delete.
	var deleted: Dictionary = bridge.delete_slot(2)
	expect_eq(deleted.get("disposition", ""), "ok", "delete_slot succeeds")
	expect_true(bool(deleted.get("removed", false)), "the existing file was removed")
	expect_eq((bridge.list_slots().get("slots", []) as Array).size(), 0, "the listing is empty again")
	var missing: Dictionary = bridge.load_slot(2)
	expect_eq(missing.get("disposition", ""), "error", "loading a removed slot errors")
	expect_eq((missing.get("error", {}) as Dictionary).get("reason", ""), "slot_not_found",
			"the missing slot is named")
	remove_tree(dir)


func test_replay_pack_unpack_round_trip() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var packed: PackedByteArray = bridge.pack_input_frame(1.0, -1.0, 0.5, 0.0, 5)
	expect_eq(packed.size(), 8, "a packed frame is 8 bytes")
	var unpacked: Dictionary = bridge.unpack_input_frame(packed)
	expect_eq(unpacked.get("disposition", ""), "ok", "unpack accepts a packed frame")
	var frame: Dictionary = unpacked.get("frame", {})
	# The round trip goes through the W0.4 quantization: 0.5 -> lroundf(63.5)
	# = 64 -> 64/127 decoded. Expect the quantized value, not the raw input.
	expect_true(absf(frame.get("move_x", 0.0) - 1.0) < 0.000001, "move_x round-trips")
	expect_true(absf(frame.get("move_z", 0.0) + 1.0) < 0.000001, "move_z round-trips")
	expect_true(absf(frame.get("look_pitch", 0.0) - 64.0 / 127.0) < 0.000001,
			"look_pitch round-trips through quantization")
	expect_eq(frame.get("action_bits", 0), 5, "action_bits round-trips")
	# A wrong-sized frame is a structured rejection.
	var bad: Dictionary = bridge.unpack_input_frame(PackedByteArray([0, 1, 2]))
	expect_eq(bad.get("disposition", ""), "error", "wrong-sized frame is rejected")


func test_replay_equality_across_bridges() -> void:
	var first := _bridge_or_skip()
	var second := _bridge_or_skip()
	if first == null or second == null:
		return
	# One deterministic packed frame sequence (the replay file shape).
	var replay: PackedByteArray = PackedByteArray()
	for index: int in range(12):
		replay.append_array(first.pack_input_frame(float(index % 4 - 2) * 0.5, -0.25, 0.125, 0.0,
				index & 0xF))
	for bridge: RefCounted in [first, second]:
		bridge.boot("")
		bridge.menu_action("boot_complete")
		bridge.menu_action("start_loading")
		bridge.menu_action("loading_complete")
		for offset: int in range(0, replay.size(), 8):
			var stepped: Dictionary = bridge.step_input_bytes(replay.slice(offset, offset + 8))
			expect_eq(stepped.get("disposition", ""), "ok", "packed frame steps")
	expect_eq(first.snapshot().get("tick", 0), 12, "first bridge tick after replay")
	expect_eq(second.snapshot().get("tick", 0), 12, "second bridge tick after replay")
	expect_eq(first.state_hash(), second.state_hash(), "identical packed frames give identical hashes")
	expect_ne(first.state_hash(), 0, "replay hash is nonzero")


func test_step_input_quantizes_axes() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	bridge.menu_action("boot_complete")
	bridge.menu_action("start_loading")
	bridge.menu_action("loading_complete")
	# Out-of-range magnitudes clamp; missing keys read as zero (W0.4 contract).
	var result: Dictionary = bridge.step_input({"move_x": 5.0, "move_z": -5.0, "action_bits": -3})
	expect_eq(result.get("disposition", ""), "ok", "clamped step succeeds")
	var snapshot: Dictionary = result.get("snapshot", {})
	expect_eq(snapshot.get("tick", 0), 1, "tick advances with the quantized frame")
	# Wrongly typed keys read as zero, never crash.
	var typed: Dictionary = bridge.step_input({"move_x": "wide", "action_bits": 1.5})
	expect_eq(typed.get("disposition", ""), "ok", "wrongly typed keys are tolerated")


## W5.5: the mission flow read-out rides the snapshot under "mission"
## (objective text/markers/counters/outcome + the mission.complete flag).
## Before a mission every value is inert and the block is always present.
func test_snapshot_mission_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("mission"), "snapshot carries the W5.5 mission block")
	var mission: Dictionary = snap.get("mission", {})
	for key: String in ["active", "outcome", "outcome_name", "complete_requested", "complete",
			"failure_reason", "objective_key", "objective_text", "objectives_active",
			"objectives_satisfied", "objectives", "markers", "counters", "movies"]:
		expect_true(mission.has(key), "mission block carries %s" % key)
	expect_eq(str(mission.get("outcome_name", "")), "playing", "outcome starts playing")
	expect_eq(bool(mission.get("complete", true)), false, "mission.complete starts false")
	expect_eq((mission.get("objectives", []) as Array).size(), 0, "no objective rows yet")
	# The mission CSV text table is content, not simulation state.
	var text_result: Dictionary = bridge.set_mission_text(
		PackedByteArray("#D#obj#D#,#D#Text#D#\n".to_utf8_buffer()))
	expect_eq(str(text_result.get("disposition", "")), "ok", "text table attaches")
	expect_eq(int(text_result.get("entries", 0)), 1, "one CSV row decoded")


## W5.6: the command-state block carries the HUD flags, the FMV seam state and
## the enable-actor census; before a mission every value is the documented
## default (the Godot driver reads this, W9/W11 consume it).
func test_snapshot_command_state_fields() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var snap: Dictionary = bridge.snapshot()
	expect_true(snap.has("command_state"), "snapshot carries the W5.6 command-state block")
	expect_true(snap.has("checkpoints_pending"), "snapshot carries the checkpoint pending count")
	var command_state: Dictionary = snap.get("command_state", {})
	for key: String in ["hud_visible", "hud_subject", "rico_vulnerable", "ai_sighted",
			"movie_queue", "movie_subject", "movie_playing", "enable_actor_requests",
			"enable_actor_applied", "enable_actor_unresolved", "actors_disabled"]:
		expect_true(command_state.has(key), "command_state carries %s" % key)
	expect_eq(bool(command_state.get("hud_visible", false)), true, "HUD starts visible")
	expect_eq(bool(command_state.get("rico_vulnerable", false)), true, "Rico starts vulnerable")
	expect_eq(bool(command_state.get("ai_sighted", false)), true, "AI starts sighted")
	expect_eq(bool(command_state.get("movie_playing", true)), false, "no movie before a mission")
	expect_eq(str(command_state.get("movie_subject", "x")), "", "no movie subject yet")
	expect_eq(int(command_state.get("movie_queue", -1)), 0, "empty movie queue")
	expect_eq(int(command_state.get("actors_disabled", -1)), 0, "no actors before a mission")


## --- W11.2/W11.5 front end -------------------------------------------------------


func test_frontend_plan_report_shape() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var report: Dictionary = bridge.frontend_plan()
	expect_eq(report.get("disposition", "missing"), "missing", "plan report has no disposition field")
	expect_eq(int(report.get("page_count", 0)), 9, "nine logical pages")
	var pages: Array = report.get("pages", [])
	expect_eq(pages.size(), 9, "one page record per Page id")
	var names: Array = []
	for page: Dictionary in pages:
		names.append(str(page.get("page", "")))
		expect_not_empty(str(page.get("title", "")), "page %s has a title" % str(page.get("page", "")))
		expect_true(page.get("items", []) is Array, "page has an items array")
	expect_eq(names, ["main", "options", "saveload", "missions", "general", "hud", "video", "audio", "controls"],
			"page order is the reference enum order")
	expect_true(int(report.get("hash", 0)) != 0, "plan hash is non-zero")
	var census: Dictionary = report.get("census", {})
	expect_true(int(census.get("logical_items", 0)) > 0, "census counts the logical rows")
	expect_eq(bool(report.get("content", true)), false, "no content service in a bare bridge")


func test_frontend_navigation_state() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var state := {"page": "main", "selected": 1, "slot_mode": 0, "quit": false}
	var result: Dictionary = bridge.frontend_navigate(state, "accept", 0)
	expect_eq(result.get("disposition", ""), "ok", "accept navigates")
	expect_eq(str(result.get("page", "")), "options", "Settings opens Options")
	expect_eq(str(result.get("action", "")), "options", "action reported")
	var moved: Dictionary = result.get("state", {})
	expect_eq(str(moved.get("page", "")), "options", "state out carries the page")
	var back: Dictionary = bridge.frontend_navigate(moved, "back", 0)
	expect_eq(str(back.get("page", "")), "main", "back returns to Main")
	expect_eq(int(back.get("selected", -1)), 1, "the opening row is selected")
	var invalid: Dictionary = bridge.frontend_navigate(state, "nope", 0)
	expect_eq(invalid.get("disposition", ""), "error", "unknown event is a structured error")
	expect_true((invalid.get("error", {}) as Dictionary).has("reason"), "error names the reason")
	# Down wraps over the six Main rows.
	var wrapped: Dictionary = bridge.frontend_navigate({"page": "main", "selected": 0}, "up", 0)
	expect_eq(int(wrapped.get("selected", -1)), 5, "up from row 0 wraps to the last row")


func test_frontend_next_mission_and_registered_list() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var ids := PackedStringArray(["A1M10", "A1M2", "A1M1"])
	expect_eq(str(bridge.frontend_next_mission(ids, "A1M1")), "A1M2", "natural order")
	expect_eq(str(bridge.frontend_next_mission(ids, "A1M2")), "A1M10", "A1M10 follows A1M2")
	expect_eq(str(bridge.frontend_next_mission(ids, "A1M10")), "A1M1", "the last wraps")
	expect_eq(str(bridge.frontend_next_mission(PackedStringArray(), "A1M1")), "",
			"empty list has no next")
	# W12.1: the full shipped catalog lists first (single table source, 201
	# `.bl` entries), then registered ids the table does not carry in map order.
	var catalog_ids: PackedStringArray = bridge.list_missions()
	expect_eq(catalog_ids.size(), 201, "the full shipped catalog is listed")
	expect_eq(str(catalog_ids[0]), "A1M1", "catalog order starts at A1M1")
	bridge.register_mission("b_mission", _synthetic_mission_bytes())
	bridge.register_mission("a_mission", _synthetic_mission_bytes())
	var listed: PackedStringArray = bridge.list_missions()
	expect_eq(listed.size(), 203, "catalog + both registered extras")
	expect_eq(str(listed[201]), "a_mission", "map order is deterministic (a first)")
	expect_eq(str(listed[202]), "b_mission", "map order is deterministic (b second)")


func test_mission_catalog_full_shape() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var rows: Array = bridge.mission_catalog()
	expect_eq(rows.size(), 201, "one row per shipped `.bl` entry")
	var counts := {"mission": 0, "activity": 0, "area": 0, "briefing": 0, "global": 0}
	var by_id := {}
	for value: Variant in rows:
		var row: Dictionary = value
		for key in ["id", "display_name", "archive_name", "category", "registered",
				"attach_scoped", "extra_world_specs"]:
			expect_true(row.has(key), "catalog row carries " + key)
		var entry_id := str(row.get("id", ""))
		by_id[entry_id] = row
		var category := str(row.get("category", ""))
		counts[category] = int(counts.get(category, 0)) + 1
	expect_eq(by_id.size(), 201, "catalog ids are unique")
	expect_eq(counts["mission"], 21, "21 story missions")
	expect_eq(counts["activity"], 123, "123 activities")
	expect_eq(counts["area"], 6, "6 employer-location areas")
	expect_eq(counts["briefing"], 22, "22 briefings")
	expect_eq(counts["global"], 29, "29 global tables")
	var a1m1: Dictionary = by_id["A1M1"]
	expect_eq(str(a1m1.get("display_name", "")), "A1M01", "story display name from missions.bl")
	expect_eq(str(a1m1.get("archive_name", "")), "a1m1_mission.bl", "archive name")
	expect_false(bool(a1m1.get("attach_scoped", true)), "A1M1 has no mission-scoped attach")
	var a1m2: Dictionary = by_id["A1M2"]
	expect_true(bool(a1m2.get("attach_scoped", false)), "A1M2 is attach-scoped")
	expect_eq((a1m2.get("extra_world_specs", []) as Array).size(), 2, "two extra worlds")
	var a2m10: Dictionary = by_id["A2M10"]
	expect_eq(str(a2m10.get("display_name", "")), "A1M10",
			"the shipped missions.bl label is kept verbatim")
	expect_eq(bridge.mission_catalog(), rows, "the catalog listing is deterministic")


func test_start_catalog_mission_without_content_is_labelled() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	bridge.menu_action("boot_complete")
	var result: Dictionary = bridge.start_mission("A2M10")
	expect_eq(str(result.get("disposition", "")), "error",
			"no content service: a shipped mission cannot resolve")
	var error: Dictionary = result.get("error", {})
	expect_true(str(error.get("reason", "")).contains("A2M10"), "the miss names the id")
	var unknown: Dictionary = bridge.start_mission("NOPE")
	expect_eq(str(unknown.get("disposition", "")), "error", "unknown id is a labelled miss")
	expect_true(str((unknown.get("error", {}) as Dictionary).get("reason", "")).contains("NOPE"),
			"the unknown id is named")


func test_start_non_a1m1_mission_is_data_driven() -> void:
	# The corpus path: JC_GAME_ROOT must be set (the runner reports it). Every
	# shipped mission starts from the one catalog table + archive resolution;
	# A2M10 proves no per-mission code exists for a mission other than A1M1.
	var root := OS.get_environment("JC_GAME_ROOT")
	if root.is_empty():
		return # no installation: the corpus path self-skips
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var booted: Dictionary = bridge.boot(root)
	expect_eq(str(booted.get("disposition", "")), "ok", "boot with JC_GAME_ROOT succeeds")
	bridge.menu_action("boot_complete")
	var started: Dictionary = bridge.start_mission("A2M10")
	expect_eq(str(started.get("disposition", "")), "ok", "A2M10 starts from the catalog")
	expect_eq(str(started.get("flow", "")), "loading", "the session moved to loading")


func test_frontend_art_class_helpers() -> void:
	if not ClassDB.class_exists("JCFrontendArt"):
		return
	var instance := ClassDB.instantiate("JCFrontendArt") as RefCounted
	var report: Dictionary = instance.plan_report()
	expect_eq(int(report.get("page_count", 0)), 9, "the pure plan report has nine pages")
	var nav: Dictionary = instance.navigate({"page": "main", "selected": 1}, "accept", 0)
	expect_eq(str(nav.get("page", "")), "options", "the pure navigator opens Options")
	expect_eq(str(nav.get("action", "")), "options", "the pure navigator reports the action")
	expect_eq(str(instance.next_mission(PackedStringArray(["A1M2", "A1M10"]), "A1M2")),
			"A1M10", "natural mission order through the helper class")


func test_frontend_art_skips_without_content() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var art: Dictionary = bridge.frontend_art()
	expect_eq(str(art.get("disposition", "")), "skipped", "no content service: art is skipped")
	expect_eq(int(art.get("texture_count", -1)), 0, "no textures without content")
	expect_eq(int(art.get("font_count", -1)), 0, "no fonts without content")


func test_frontend_mission_rows_without_content() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	var rows: Array = bridge.frontend_mission_rows()
	expect_eq(rows.size(), 0, "no content service: no mission rows")


func test_frontend_mission_rows_match_the_reference_catalog() -> void:
	# The corpus path: JC_GAME_ROOT must be set (the runner reports it). The
	# reference viewer's Mission Select lists 129 playable missions; the first
	# row carries the objective/trigger counts and the resolved scene entry.
	var root := OS.get_environment("JC_GAME_ROOT")
	if root.is_empty():
		return # no installation: the corpus path self-skips
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var booted: Dictionary = bridge.boot(root)
	expect_eq(str(booted.get("disposition", "")), "ok", "boot with JC_GAME_ROOT succeeds")
	var rows: Array = bridge.frontend_mission_rows()
	expect_eq(rows.size(), 129, "129 playable missions, like the reference")
	var first: Dictionary = rows[0]
	expect_eq(str(first.get("id", "")), "A1M1", "the catalog starts at A1M1")
	expect_eq(str(first.get("label", "")),
		"A1M1  5 OBJ  117 TRG  st_sea_puertoprimobeach.blo",
		"the first label matches the reference row text")
