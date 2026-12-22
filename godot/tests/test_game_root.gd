extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")


## Records the movie-finish forwards the root sends to the mission owner; the
## FMV layer itself must never call it.
class FinishSpy extends RefCounted:
	var calls: Array = []
	var diagnostics: Array = []

	func movie_finish(skipped: bool) -> Dictionary:
		calls.append(skipped)
		return {"disposition": "ok"}

	func diagnostics_note(counter: String, delta: int) -> bool:
		diagnostics.append([counter, delta])
		return true


## Synthetic converted-movie metadata.json (the fmv_manifest.hpp schema).
func _movie_manifest_text() -> String:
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
		"audio_tracks": [],
	}) + "\n"

## Tests for JCGameRoot: composition, manifest injection, fixed tick and the
## documented step contract (implementation plan 3.3 and 6.1).


func test_physics_rate_setting_matches_contract() -> void:
	var configured: int = int(ProjectSettings.get_setting("physics/common/physics_ticks_per_second", 0))
	expect_eq(configured, JCGameRoot.FIXED_TICKS_PER_SECOND, "project physics rate is 120")
	expect_eq(JCGameRoot.FIXED_TICKS_PER_SECOND, 120, "contract rate is 120")
	expect_true(absf(JCGameRoot.FIXED_DT - 1.0 / 120.0) < 0.0000001, "fixed dt is 1/120")


func test_initialize_without_installation_keeps_running() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	game_root.initialize()
	expect_true(game_root.initialized, "game root initialized without installation")
	expect_true(game_root.asset_manifest != null, "manifest service created")
	expect_true(game_root.debug_log != null, "debug log service created")
	if game_root.asset_manifest != null:
		expect_false(game_root.asset_manifest.validated, "manifest reports invalid without JC_GAME_ROOT")
	if game_root.debug_log != null:
		expect_true(game_root.debug_log.has_warnings(), "missing installation is a warning")
		expect_false(game_root.debug_log.has_errors(), "missing installation is not an error")
	expect_eq(game_root.tick, 0, "tick starts at zero")
	game_root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(game_root.tick, 1, "step still advances without installation")
	game_root.free()
	set_game_root(previous)


func test_initialize_with_synthetic_installation() -> void:
	var dir: String = create_temp_dir("game_root_install")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	var previous: String = set_game_root(dir)

	var game_root := JCGameRoot.new()
	game_root.initialize()
	expect_true(game_root.initialized, "game root initialized")
	if game_root.asset_manifest != null:
		expect_true(game_root.asset_manifest.validated, "manifest validates from JC_GAME_ROOT")
		expect_not_empty(game_root.asset_manifest.cache_key(), "cache key available")
	if game_root.debug_log != null:
		expect_false(game_root.debug_log.has_warnings(), "valid installation logs no warning")
		expect_false(game_root.debug_log.has_errors(), "valid installation logs no error")
		expect_true(game_root.debug_log.contains("installation manifest ready"), "manifest summary logged")

	game_root.free()
	set_game_root(previous)
	remove_tree(dir)


func test_tick_is_deterministic_across_instances() -> void:
	var previous: String = set_game_root("")
	var first := JCGameRoot.new()
	var second := JCGameRoot.new()
	first.initialize()
	second.initialize()
	for _index: int in range(240):
		first.step_once(JCGameRoot.FIXED_DT)
		second.step_once(JCGameRoot.FIXED_DT)
	expect_eq(first.tick, 240, "first instance tick count")
	expect_eq(second.tick, 240, "second instance tick count")
	expect_eq(first.state_hash(), second.state_hash(), "state hash matches after identical steps")
	expect_eq(first.tick, second.tick, "identical step counts give identical ticks")
	first.free()
	second.free()
	set_game_root(previous)


func test_step_once_ignores_dt_magnitude() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	game_root.initialize()
	game_root.step_once(0.001)
	game_root.step_once(1.0)
	game_root.step_once(-0.5)
	expect_eq(game_root.tick, 3, "tick advances once per step regardless of dt")
	expect_true(absf(game_root.last_step_dt - (-0.5)) < 0.0000001, "last dt retained for diagnostics only")
	game_root.free()
	set_game_root(previous)


func test_step_once_initializes_lazily() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	expect_false(game_root.initialized, "fresh node is not initialized")
	game_root.step_once(JCGameRoot.FIXED_DT)
	expect_true(game_root.initialized, "step_once initializes the composition root")
	expect_eq(game_root.tick, 1, "first lazy step advances tick")
	game_root.free()
	set_game_root(previous)


func test_physics_process_drives_step_once() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	scene_tree.root.add_child(game_root)
	expect_true(game_root.initialized, "_ready initializes the composition root")
	expect_true(game_root.is_physics_processing(), "_physics_process is enabled")
	game_root._physics_process(JCGameRoot.FIXED_DT)
	game_root._physics_process(JCGameRoot.FIXED_DT)
	expect_eq(game_root.tick, 2, "physics frames advance the integer tick")
	scene_tree.root.remove_child(game_root)
	game_root.free()
	set_game_root(previous)


func test_shutdown_clears_state() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	game_root.initialize()
	game_root.step_once(JCGameRoot.FIXED_DT)
	game_root.shutdown()
	expect_false(game_root.initialized, "shutdown clears initialized")
	expect_eq(game_root.tick, 0, "shutdown resets tick")
	expect_eq(game_root.asset_manifest, null, "shutdown releases services")
	game_root.free()
	set_game_root(previous)


## W5.4: an active fade request creates the full-rect overlay with the snapshot
## alpha; an inactive one hides it again (presentation only).
func test_sequence_fade_applies_and_clears() -> void:
	var game_root := JCGameRoot.new()
	game_root.hud_layer = CanvasLayer.new()
	game_root.apply_sequencer_presentation(
		{"sequence": {"active": true, "fade": {"active": true, "alpha": 0.5}}})
	expect_true(game_root.sequence_fade_rect != null, "fade overlay created")
	if game_root.sequence_fade_rect != null:
		expect_true(game_root.sequence_fade_rect.visible, "fade overlay visible while active")
		expect_true(absf(game_root.sequence_fade_rect.color.a - 0.5) < 0.0001,
			"fade alpha follows the snapshot")
	game_root.apply_sequencer_presentation(
		{"sequence": {"active": false, "fade": {"active": true, "alpha": 1.0}}})
	if game_root.sequence_fade_rect != null:
		expect_false(game_root.sequence_fade_rect.visible, "fade overlay hides when inactive")
	game_root.shutdown()
	if game_root.hud_layer != null:
		game_root.hud_layer.free()
	game_root.free()


## W5.4: the decoded Matrix4x3 camera override is applied as a Godot basis
## (columns are right/up/forward; the third axis is -forward) with the fourth
## row as the eye position.
func test_sequence_camera_override_applies_matrix() -> void:
	var game_root := JCGameRoot.new()
	var camera := Camera3D.new()
	scene_tree.root.add_child(camera)
	game_root.camera = camera
	var matrix := PackedFloat32Array([
		1.0, 0.0, 0.0,
		0.0, 1.0, 0.0,
		0.0, 0.0, 1.0,
		10.0, 20.0, 30.0,
	])
	game_root.apply_sequencer_presentation(
		{"sequence": {"active": true, "camera": {"valid": true, "name": "wide", "matrix": matrix}}})
	expect_true(camera.global_transform.origin.distance_to(Vector3(10.0, 20.0, 30.0)) < 0.0001,
		"camera eye follows the matrix fourth row")
	expect_true(camera.global_transform.basis.z.distance_to(Vector3(0.0, 0.0, -1.0)) < 0.0001,
		"camera basis z is the negated forward column (Godot looks down -Z)")
	scene_tree.root.remove_child(camera)
	camera.free()
	game_root.free()


## W5.5: the minimal objective HUD renders the snapshot's mission block
## (objective text + counter progress, then the complete/failed outcome line).
func test_mission_hud_shows_objective_and_outcome() -> void:
	var game_root := JCGameRoot.new()
	game_root.hud_layer = CanvasLayer.new()
	game_root.update_mission_hud({
		"objective_text": "Meet with Sheldon",
		"complete": false,
		"outcome_name": "playing",
		"counters": [{"name": "Assault_2", "count": 3, "target": 7}],
	})
	expect_true(game_root.mission_hud != null, "mission HUD label created")
	if game_root.mission_hud != null:
		expect_true(game_root.mission_hud.text.contains("Meet with Sheldon"),
			"objective text shown")
		expect_true(game_root.mission_hud.text.contains("Assault_2 3/7"),
			"counter progress shown")
	game_root.update_mission_hud({"complete": true, "outcome_name": "complete"})
	if game_root.mission_hud != null:
		expect_eq(game_root.mission_hud.text, "MISSION COMPLETE", "complete outcome line")
	game_root.update_mission_hud({"complete": false, "outcome_name": "failed",
		"failure_reason": "gameover"})
	if game_root.mission_hud != null:
		expect_true(game_root.mission_hud.text.begins_with("MISSION FAILED"),
			"failed outcome line")
	# Bare root (no HudLayer): guarded no-op, never a crash.
	var bare := JCGameRoot.new()
	bare.update_mission_hud({"objective_text": "x"})
	expect_true(bare.mission_hud == null, "no HUD node without a HudLayer")
	bare.free()
	game_root.shutdown()
	if game_root.hud_layer != null:
		game_root.hud_layer.free()
	game_root.free()


## W11.1: the movie layer observes the snapshot command state, advances on the
## fixed tick and reports a skip; the ROOT (not the layer) forwards the report
## to the mission owner. Headless-safe without content or display.
func test_movie_layer_observes_snapshot_and_forwards_the_report() -> void:
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	game_root.initialize()
	expect_true(game_root.movie_control != null, "the FMV node exists after initialize")
	if game_root.movie_control == null:
		game_root.shutdown()
		set_game_root(previous)
		return
	var registered: Dictionary = game_root.register_movie_from_manifest("M01Intro",
			_movie_manifest_text())
	expect_eq(registered.get("disposition", ""), "ok", "synthetic movie registers")
	# wall_start is the mission tick time, never a clock read: tick 1500 at the
	# fixed 120 Hz rate is 12.5 s handed to the movie layer.
	game_root.tick = 1500
	game_root.last_snapshot = {
		"command_state": {"movie_playing": true, "movie_subject": "M01Intro"},
	}
	game_root._drive_movie_layer()
	expect_true(game_root.movie_control.playing, "the play request starts the movie")
	expect_true(absf(game_root.movie_control.wall_start - 12.5) < 0.0001,
			"wall_start is the tick-derived mission time")
	for _tick: int in range(120):
		game_root._drive_movie_layer()
	expect_eq(game_root.movie_control.frames_decoded, 30,
			"121 fixed ticks (start tick + one second) decode 30 frames")
	# The layer only reports; the root forwards to the mission-owner bridge.
	var spy := FinishSpy.new()
	game_root.game_bridge = spy
	var skipped: bool = game_root.movie_control.handle_input_action("jc_use", true)
	expect_true(skipped, "use skips the movie")
	expect_false(game_root.movie_control.playing, "skip ends playback")
	expect_eq(spy.calls.size(), 1, "the root forwarded exactly one finish report")
	if spy.calls.size() == 1:
		expect_true(spy.calls[0], "the forwarded report is a skip")
	# W14.9: a queued movie replaced before its first frame is forwarded once
	# as a diagnostics queue drop (presentation-only, never the simulation).
	game_root.register_movie_from_manifest("M01Outro", _movie_manifest_text())
	game_root.last_snapshot = {
		"command_state": {"movie_playing": false, "movie_subject": "M01Intro"},
	}
	game_root._drive_movie_layer() # clears the in-flight finish report
	game_root.last_snapshot = {
		"command_state": {"movie_playing": true, "movie_subject": "M01Intro"},
	}
	game_root._drive_movie_layer() # starts M01Intro
	game_root.last_snapshot = {
		"command_state": {"movie_playing": true, "movie_subject": "M01Outro"},
	}
	game_root._drive_movie_layer() # replaces M01Intro before its first frame
	expect_eq(game_root.movie_control.movie_drops, 1, "one replaced movie is a drop")
	expect_eq(spy.diagnostics.size(), 1, "the root forwards the drop once")
	if spy.diagnostics.size() == 1:
		expect_eq(spy.diagnostics[0][0], "movie_queue_drops", "the diagnostics counter name")
		expect_eq(spy.diagnostics[0][1], 1, "one drop")
	game_root._drive_movie_layer()
	expect_eq(spy.diagnostics.size(), 1, "the delta is forwarded once")
	game_root.shutdown()
	game_root.free()
	set_game_root(previous)


## W14.24: the production subject index (written by
## tools/convert_mission_fmv.py) is the only owner of the mission subject ->
## converted manifest mapping; the root registers exactly what it lists and
## treats a missing index or mission as a normal "missing", never a crash.
func test_mission_movie_index_registers_subjects() -> void:
	var directory: String = create_temp_dir("mission_movies")
	if directory.is_empty():
		return
	var video_root: String = directory.path_join("video")
	var manifest_dir: String = video_root.path_join("0123456789abcdef")
	DirAccess.make_dir_recursive_absolute(manifest_dir)
	write_fixture_text(manifest_dir, "metadata.json", _movie_manifest_text())
	write_fixture_text(video_root, "mission_movies.json", JSON.stringify({
		"schema_version": 1,
		"missions": {
			"A1M1": [
				{"subject": "a1m1_intro_sequence", "movie": "M01Intro",
					"manifest": "0123456789abcdef/metadata.json"},
				{"subject": "A1M1_fmvoutro_relayed_play", "movie": "M01Outro",
					"manifest": "0123456789abcdef/metadata.json"},
			],
		},
	}) + "\n")
	var game_root := JCGameRoot.new()
	var production_root: String = JCGameRoot.video_import_root()
	expect_true(production_root.ends_with("build/import/video"),
			"the production video root is the build import dir: %s" % production_root)
	expect_false(production_root.contains(".."), "the production video root is simplified")
	var report: Dictionary = game_root.register_mission_movies("A1M1", video_root)
	expect_eq(String(report.get("disposition", "")), "ok", "the index rows register")
	expect_eq((report.get("registered", []) as Array).size(), 2, "two subjects registered")
	if game_root.movie_control != null:
		expect_true(game_root.movie_control.movies.has("a1m1_intro_sequence"),
				"the intro subject resolves")
		expect_true(game_root.movie_control.movies.has("A1M1_fmvoutro_relayed_play"),
				"the outro subject resolves")
		var entry: Dictionary = game_root.movie_control.movies.get("a1m1_intro_sequence", {})
		expect_eq(int((entry.get("manifest", {}) as Dictionary).get("frame_count", 0)), 247,
				"the registered manifest is the converted one")
	# A mission the index does not list, and a missing index, are "missing".
	expect_eq(String(game_root.register_mission_movies("ZZZ", video_root).get(
			"disposition", "")), "missing", "an unlisted mission is missing")
	expect_eq(String(game_root.register_mission_movies("A1M1",
			directory.path_join("absent")).get("disposition", "")), "missing",
			"a missing index is missing")
	# A malformed index is a structured error, not a crash.
	write_fixture_text(video_root, "mission_movies.json", "[]\n")
	expect_eq(String(game_root.register_mission_movies("A1M1", video_root).get(
			"disposition", "")), "error", "a malformed index is an error")
	game_root.free()
	remove_tree(directory)


## W5.6: the command-state HUD consumes the snapshot block (HUD flag, FMV
## label, invulnerability/blindness markers) and stays headless-safe.
func test_command_hud_consumes_snapshot_flags() -> void:
	var game_root := JCGameRoot.new()
	game_root.hud_layer = CanvasLayer.new()
	game_root.apply_command_state({
		"hud_visible": true,
		"movie_playing": true,
		"movie_subject": "M01Intro",
		"rico_vulnerable": false,
		"ai_sighted": false,
	})
	expect_true(game_root.command_hud != null, "command HUD label created")
	if game_root.command_hud != null:
		expect_true(game_root.command_hud.visible, "command HUD visible while HUD is on")
		expect_true(game_root.command_hud.text.contains("FMV: M01Intro"), "FMV label shown")
		expect_true(game_root.command_hud.text.contains("INVULNERABLE"), "invulnerable marker")
		expect_true(game_root.command_hud.text.contains("AI BLIND"), "blind marker")
	# A movie stop keeps the label but reports the queue; cleared flags vanish.
	game_root.apply_command_state({
		"hud_visible": true,
		"movie_playing": false,
		"movie_subject": "M01Intro",
		"movie_queue": 2,
		"rico_vulnerable": true,
		"ai_sighted": true,
	})
	if game_root.command_hud != null:
		expect_true(game_root.command_hud.text.contains("FMV queued: 2"), "queue label")
		expect_false(game_root.command_hud.text.contains("INVULNERABLE"), "marker cleared")
	# The HUD flag hides the labels.
	game_root.apply_command_state({"hud_visible": false, "movie_playing": true,
		"movie_subject": "M01Outro"})
	if game_root.command_hud != null:
		expect_false(game_root.command_hud.visible, "HUD flag hides the command HUD")
	# Bare root (no HudLayer): guarded no-op, never a crash.
	var bare := JCGameRoot.new()
	bare.apply_command_state({"movie_playing": true, "movie_subject": "x"})
	expect_true(bare.command_hud == null, "no HUD node without a HudLayer")
	bare.free()
	game_root.shutdown()
	if game_root.hud_layer != null:
		game_root.hud_layer.free()
	game_root.free()


## W7.4: the mounted-gun presentation row is produced only for a mounted,
## entered gunner seat and maps the snapshot fields (aim, muzzle, census,
## decoded effect/sound ids) onto the Godot-facing Dictionary.
func test_mounted_gun_presentation_mapping() -> void:
	var game_root := JCGameRoot.new()
	var vehicle := {
		"mounted": true,
		"seat_kind": 1,
		"gun_entered": true,
		"gun_weapon_id": 34,
		"gun_weapon_name": "Sheldons M60",
		"gun_yaw": 0.25,
		"gun_pitch": -0.1,
		"gun_recoil": 0.014,
		"gun_muzzle": [1.5, 2.45, 2.443164],
		"gun_shots": 2,
		"gun_ammo": -1,
		"gun_cooldown_ticks": 4,
		"gun_muzzle_effect": "weap_007",
		"gun_fire_sound_id": 11,
		"gun_impact_effect": "bullet_hit",
		"gun_impact_sound_id": -1,
		"gun_impact_material_name": "flesh",
	}
	var row: Dictionary = game_root.mounted_gun_presentation(vehicle)
	expect_eq(int(row.get("weapon_id", -1)), 34, "resolved weapon id")
	expect_eq(str(row.get("weapon_name", "")), "Sheldons M60", "weapon name")
	expect_true(absf(float(row.get("pitch", 0.0)) - (-0.1 + 0.014)) < 0.000001,
		"pitch includes recoil")
	expect_true((row.get("muzzle", Vector3.ZERO) as Vector3).distance_to(
		Vector3(1.5, 2.45, 2.443164)) < 0.000001, "muzzle is the mount pivot")
	expect_eq(int(row.get("shots", 0)), 2, "shot census")
	expect_eq(int(row.get("ammo", 0)), -1, "unlimited ammo marker")
	expect_eq(str(row.get("muzzle_effect", "")), "weap_007", "decoded muzzle effect id")
	expect_eq(int(row.get("fire_sound_id", -1)), 11, "decoded fire sound id")
	expect_eq(str(row.get("impact_effect", "")), "bullet_hit", "impact effect")
	expect_eq(str(row.get("impact_material", "")), "flesh", "impact material")
	# Not a gunner seat / not entered / not mounted: no row.
	expect_true(game_root.mounted_gun_presentation(
		{"mounted": true, "seat_kind": 0, "gun_entered": true}).is_empty(),
		"driver seat has no mounted-gun row")
	expect_true(game_root.mounted_gun_presentation(
		{"mounted": true, "seat_kind": 1, "gun_entered": false}).is_empty(),
		"an un-entered gun has no row")
	expect_true(game_root.mounted_gun_presentation({"mounted": false}).is_empty(),
		"an unmounted vehicle has no row")
	game_root.free()


## W7.1: the realized vehicle actor node gets its tire model and one seat
## attachment marker per decoded seat (presentation only; the body mesh is the
## actor node itself).
func test_vehicle_actor_node_structure() -> void:
	var game_root := JCGameRoot.new()
	var actor := MeshInstance3D.new()
	actor.mesh = BoxMesh.new()
	var driver_matrix := PackedFloat32Array([
		-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, -1.0, -0.4, 0.63, -0.44,
	])
	var gunner_matrix := PackedFloat32Array([
		1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.3, 2.3, 1.05,
	])
	var outcome := {
		"kind": "vehicle",
		"tire_mesh": BoxMesh.new(),
		"seats": [
			{"kind_name": "driver", "matrix": driver_matrix, "gun_available": false,
				"gunner_clip": ""},
			{"kind_name": "gunner", "matrix": gunner_matrix, "gun_available": true,
				"gunner_clip": "using_mtd_gun.anim"},
		],
	}
	var added: int = game_root._decorate_vehicle_actor(actor, outcome)
	expect_eq(added, 3, "tire + two seat markers")
	var tire := actor.get_node_or_null("TireModel")
	expect_true(tire is MeshInstance3D, "tire child is a MeshInstance3D")
	if tire is MeshInstance3D:
		expect_true((tire as MeshInstance3D).mesh != null, "tire carries the decoded mesh")
		expect_eq(str((tire as MeshInstance3D).get_meta("provenance", "")), "decoded",
			"tire provenance is decoded")
	var driver := actor.get_node_or_null("Seat_0_driver")
	expect_true(driver is Marker3D, "driver seat marker")
	if driver is Marker3D:
		var marker := driver as Marker3D
		expect_true(marker.position.distance_to(Vector3(-0.4, 0.63, -0.44)) < 0.0001,
			"seat origin is the authored translation")
		expect_true(marker.basis.x.distance_to(Vector3(-1.0, 0.0, 0.0)) < 0.0001,
			"seat basis keeps the authored -x column")
	var gunner := actor.get_node_or_null("Seat_1_gunner")
	expect_true(gunner is Marker3D, "gunner seat marker")
	if gunner is Marker3D:
		expect_eq(str((gunner as Marker3D).get_meta("gunner_clip", "")), "using_mtd_gun.anim",
			"gunner clip metadata")
		expect_true(bool((gunner as Marker3D).get_meta("gun_available", false)),
			"gun availability metadata")
	# A non-vehicle outcome adds nothing.
	var plain := MeshInstance3D.new()
	expect_eq(game_root._decorate_vehicle_actor(plain, {"kind": "agent"}), 0,
		"no decoration without vehicle data")
	# The pure transform helper: a short array is identity, never a crash.
	expect_true(game_root.vehicle_seat_transform(PackedFloat32Array()).is_equal_approx(
		Transform3D.IDENTITY), "short matrix is identity")
	plain.free()
	actor.free()
	game_root.free()


## --- W11.2/W11.5 front end ---------------------------------------------------


## A minimal bridge stand-in for the mission result wiring: only the methods
## _update_mission_result()/_on_frontend_result_continue_requested() call.
class FakeFrontendBridge extends RefCounted:
	var flow: String = "playing"
	var actions: Array = []

	func flow_state() -> String:
		return flow

	func menu_action(action: String) -> Dictionary:
		actions.append(action)
		if action == "mission_complete":
			flow = "complete"
		elif action == "mission_failed":
			flow = "failed"
		elif action == "to_front_end":
			flow = "front_end"
		return {"disposition": "ok", "flow": flow}

	func list_missions() -> PackedStringArray:
		return PackedStringArray(["A1M1", "A1M2"])

	func frontend_next_mission(_ids: PackedStringArray, _current: String) -> String:
		return "A1M2"


func test_frontend_menu_created_at_boot() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	expect_true(root.frontend_menu != null, "front end created at boot")
	if root.frontend_menu != null:
		expect_eq(root.frontend_menu.current_page, "main", "front end starts on Main")
		expect_true(root.frontend_menu.is_shown(), "front end is shown at boot")
		expect_true(root.frontend_menu.get_node_or_null("Pages/PageMissions") != null,
				"native Missions page exists")
	root.shutdown()
	expect_true(root.frontend_menu == null, "shutdown frees the front end")
	root.free()


func test_frontend_settings_apply_and_persist_to_user() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	var menu := root.frontend_menu
	expect_true(menu != null, "front end exists for settings")
	if menu == null:
		root.free()
		return
	# Isolate the profile under user:// so the developer's real settings.cfg
	# is never read or written by this test.
	var dir := "user://tests/game_root_frontend_settings"
	remove_tree(dir)
	DirAccess.make_dir_recursive_absolute(dir)
	var path := dir.path_join("settings.cfg")
	var model = menu.settings_model()
	# Synthetic plan rows so the model carries the three settings this test
	# moves (a bare run's native plan has no authored radio/spinner rows).
	menu.configure({"pages": [
		{"page": "video", "items": [
			{"id": "video.row0", "label": "Post Effects", "action": "adjust_setting",
				"setting_id": 20, "options": ["Off", "On"]},
			{"id": "video.row7", "label": "Scene Complexity", "action": "adjust_setting",
				"setting_id": 17, "options": ["Low", "Medium", "High"]},
		]},
		{"page": "audio", "items": [
			{"id": "audio.row0", "label": "Music volume", "action": "adjust_setting",
				"setting_id": 1, "value_step": 0.05},
		]},
	]}, {})
	model.path = path
	model.reset_all()
	# Pin the two toggles this test moves to their defaults first.
	model.set_value("20", 0)
	model.set_value("17", 0)
	root._apply_frontend_setting("20")
	root._apply_frontend_setting("17")
	menu.set_hud_on(true)
	menu._toggle_hud()
	expect_false(root.frontend_hud_enabled, "the HUD master reaches the root")
	expect_true(FileAccess.file_exists(path), "the toggle persisted under user://")
	model.set_value("20", 1)
	root._on_frontend_setting_adjusted(20, 1)
	expect_true(root.shadow_enabled, "post effects on enables the projected-shadow A/B")
	model.set_value("20", 0)
	root._on_frontend_setting_adjusted(20, -1)
	expect_false(root.shadow_enabled, "post effects off disables it")
	model.set_value("17", 1)
	root._on_frontend_setting_adjusted(17, 1)
	expect_true(absf(root.frontend_lod_scale - 1.0) < 1e-6, "medium keeps the LOD bands")
	model.set_value("17", 2)
	root._on_frontend_setting_adjusted(17, 1)
	expect_true(absf(root.frontend_lod_scale - 1.5) < 1e-6, "high extends the LOD bands")
	# The bare headless run has no W10 buses; the bus write is guarded.
	var music_index := AudioServer.get_bus_index("Music")
	model.set_value("1", 0.5)
	root._on_frontend_setting_adjusted(1, -1)
	if music_index >= 0:
		expect_true(AudioServer.get_bus_volume_db(music_index) < 0.0,
			"the music volume reaches its bus")
		AudioServer.set_bus_volume_db(music_index, 0.0)
	remove_tree(dir)
	root.shutdown()
	root.free()


func test_frontend_mission_result_flow() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	var fake := FakeFrontendBridge.new()
	root.game_bridge = fake
	root.active_mission_id = "A1M1"
	root.last_snapshot = {"mission": {"outcome_name": "complete"}}
	root._update_mission_result()
	expect_eq(fake.actions, ["mission_complete"], "the complete outcome drives the flow event once")
	expect_true(root.frontend_menu.result_visible, "the result screen is shown")
	expect_eq(root.frontend_menu.result_next_mission(), "A1M2", "the next mission is resolved")
	# A second tick does not repeat the transition or the screen.
	root._update_mission_result()
	expect_eq(fake.actions.size(), 1, "the result is shown once per mission")
	root._on_frontend_result_continue_requested()
	expect_eq(str(fake.actions.back()), "to_front_end", "Continue returns to the front end")
	expect_false(root.frontend_menu.result_visible, "the result screen hides")
	expect_eq(root.frontend_menu.current_page, "main", "Continue lands on Main")
	root.shutdown()
	root.free()
