extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")
const SkinnedFixture = preload("res://tests/test_character_skinned.gd")

## Tests for the W4.5 water locomotion read-out seam and the W4.4 flight clip
## playback wiring (both landed in W4.5):
##   - the snapshot["water"] shape (active/state/state_name/depth/submerged/
##     state_hash) through JCGameBridge, at rest and after steps;
##   - the native flight phase -> clip mapping table (FLIGHT_CLIP_BY_PHASE,
##     the gliding split on canopy_open, the native loop policy);
##   - the deterministic clip driver (apply_flight_clip): play on clip change,
##     advance at the fixed delta, seek the phase time — looping clips WRAP,
##     one-shot clips CLAMP and hold the last frame; no wall clock;
##   - the labelled unresolved-clip skip (never a crash) and the inactive reset;
##   - the corpus clip resolution (record 3684687211) via the stand-in build.
## Extension-gated tests return early when the binary is absent; the corpus
## test skips itself when JC_GAME_ROOT is unset. The synthetic character uses
## the test_character_skinned fixtures (SKL root_bone/child_a/child_b + the
## 1.0 s ANIM v2 clip) — no original assets, no install root.


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func _scene_root_with_rig() -> Node:
	# The proven _flight_scene_root pattern (test_parachute.gd): World3D +
	# PlayerRig + Camera + HudLayer, so initialize() resolves every node.
	# The synthetic tests skip initialize(), so the rig member is assigned
	# directly (the character build attaches under it).
	var root := JCGameRoot.new()
	var world := Node3D.new()
	world.name = "World3D"
	root.add_child(world)
	var rig := Node3D.new()
	rig.name = "PlayerRig"
	root.add_child(rig)
	var cam := Camera3D.new()
	cam.name = "Camera"
	rig.add_child(cam)
	var hud := CanvasLayer.new()
	hud.name = "HudLayer"
	root.add_child(hud)
	root.player_rig = rig
	return root


func _freefall_cursor(phase_time: float) -> Dictionary:
	return {
		"active": true, "phase_name": "freefall", "canopy_open": false,
		"phase_time": phase_time,
	}


# --- the snapshot water read-out -------------------------------------------------

func test_water_snapshot_shape_via_bridge() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return  # extension not loaded; nothing to test
	bridge.boot("")
	var water: Variant = (bridge.snapshot() as Dictionary).get("water", null)
	if not (water is Dictionary):
		fail("snapshot carries a water Dictionary")
		return
	var dictionary: Dictionary = water
	for key: String in ["active", "state", "state_name", "depth", "submerged",
			"state_hash"]:
		expect_true(dictionary.has(key), "water snapshot carries %s" % key)
	# At rest (no terrain, no steps): inactive, state None, zeroed read-outs.
	expect_eq(dictionary.get("active", true), false, "no water state at rest is inactive")
	expect_eq(dictionary.get("state", -1), 0, "the resting water state is None (0)")
	expect_eq(dictionary.get("state_name", ""), "none", "the resting water state name")
	expect_eq(dictionary.get("depth", -1.0), 0.0, "the resting depth is zero")
	expect_eq(dictionary.get("submerged", true), false, "nothing is submerged at rest")
	expect_eq(dictionary.get("state_hash", -1), 0, "the resting water hash is zero")


func test_water_snapshot_stays_inactive_without_terrain() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	bridge.menu_action("boot_complete")
	bridge.menu_action("start_loading")
	bridge.menu_action("loading_complete")
	var last: Dictionary = {}
	for _index: int in range(10):
		var stepped: Dictionary = bridge.step_input({})
		expect_eq(stepped.get("disposition", ""), "ok", "step succeeds without terrain")
		last = stepped.get("snapshot", {})
	var water: Variant = last.get("water", null)
	if not (water is Dictionary):
		fail("stepped snapshot carries a water Dictionary")
		return
	# No terrain attached: the water evaluation never engages (None every tick).
	expect_eq(water.get("active", true), false, "water stays inactive without terrain")
	expect_eq(water.get("state_name", ""), "none", "the water state name stays none")
	expect_eq(water.get("state_hash", -1), 0, "the resting water hash stays zero")


# --- the native flight clip mapping table ------------------------------------------

func test_flight_clip_phase_mapping_is_the_native_table() -> void:
	var root := JCGameRoot.new()
	expect_eq(root.flight_clip_for({"phase_name": "freefall"}), "mhfreefall",
			"freefall maps to mhfreefall")
	expect_eq(root.flight_clip_for({"phase_name": "deploying"}), "freefall_pullcord",
			"deploying maps to freefall_pullcord")
	expect_eq(root.flight_clip_for({"phase_name": "gliding", "canopy_open": false}),
			"chute_unfolding", "gliding before the canopy opens maps to chute_unfolding")
	expect_eq(root.flight_clip_for({"phase_name": "gliding", "canopy_open": true}),
			"chute_fwd", "gliding under the open canopy maps to chute_fwd")
	# The held-action clips under the open canopy (native precedence:
	# braking > steering > glide; missing keys default to no action).
	expect_eq(root.flight_clip_for({"phase_name": "gliding", "canopy_open": true, "turn": -1}),
			"chute_trn_lft", "steering left under the canopy maps to chute_trn_lft")
	expect_eq(root.flight_clip_for({"phase_name": "gliding", "canopy_open": true, "turn": 1}),
			"chute_trn_rgt", "steering right under the canopy maps to chute_trn_rgt")
	expect_eq(root.flight_clip_for({"phase_name": "gliding", "canopy_open": true, "braking": true}),
			"chute_brake", "braking under the canopy maps to chute_brake")
	expect_eq(
			root.flight_clip_for({
				"phase_name": "gliding", "canopy_open": true, "turn": 1, "braking": true
			}),
			"chute_brake", "braking wins over steering (native precedence)")
	expect_eq(
			root.flight_clip_for({
				"phase_name": "gliding", "canopy_open": false, "turn": -1, "braking": true
			}),
			"chute_unfolding", "the held-action clips only apply under the OPEN canopy")
	expect_eq(root.flight_clip_for({"phase_name": "landing"}), "land_chute",
			"landing maps to land_chute")
	expect_eq(root.flight_clip_for({"phase_name": "ground"}), "",
			"ground maps to no flight clip (the on-foot driver owns it)")
	expect_eq(root.flight_clip_for({}), "", "an empty cursor maps to no clip")
	# The native loop policy: the long flight loops + the held-action clips.
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("mhfreefall", false), true,
			"mhfreefall loops")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("chute_fwd", false), true,
			"chute_fwd loops")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("chute_trn_lft", false), true,
			"chute_trn_lft loops while held")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("chute_trn_rgt", false), true,
			"chute_trn_rgt loops while held")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("chute_brake", false), true,
			"chute_brake loops while held")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("land_chute", false), false,
			"land_chute is a one-shot (no loop flag in ANIM v2)")
	expect_eq(JCGameRoot.FLIGHT_LOOPING_CLIPS.get("chute_unfolding", false), false,
			"chute_unfolding is a one-shot (no loop flag in ANIM v2)")


# --- the deterministic clip driver --------------------------------------------------

func test_flight_clip_driver_without_character_is_noop() -> void:
	# No initialize(): no bridge, no install root — the driver must be a
	# guarded no-op (and the corpus env must not leak into this test).
	var root := _scene_root_with_rig()
	root.apply_flight_clip(_freefall_cursor(0.5))
	expect_eq(root._applied_flight_clip, "", "no character: no clip is applied")
	root.free()


func test_flight_clip_plays_wraps_and_clamps() -> void:
	if not ClassDB.class_exists("JCCharacterBridge"):
		return  # extension not loaded; nothing to test
	var fixture := SkinnedFixture.new()
	var root := _scene_root_with_rig()
	var clips: Array = [
		{"name": "mhfreefall", "bytes": fixture._anim_bytes()},
		{"name": "land_chute", "bytes": fixture._anim_bytes()},
		{"name": "chute_trn_lft", "bytes": fixture._anim_bytes()},
	]
	var built: Dictionary = root.build_player_character(fixture._skl_bytes(), clips,
			fixture._skinned_rbm_bytes())
	expect_eq(built.get("disposition", ""), "ok", "the synthetic character builds")
	if built.get("disposition", "") != "ok":
		root.free()
		return
	# Looping clip: phase_time 0.5 seeks to 0.5 (the fixture clip is 1.0 s).
	root.apply_flight_clip(_freefall_cursor(0.5))
	expect_eq(root._applied_flight_clip, "mhfreefall", "freefall plays mhfreefall")
	var position: Dictionary = root.character_bridge.playback_position()
	expect_eq(position.get("disposition", ""), "ok", "playback position is readable")
	expect_true(abs(float(position.get("position", -1.0)) - 0.5) < 1e-6,
			"the looping clip seeks to the wrapped phase time (0.5)")
	# Looping clip: phase_time 1.5 wraps back to 0.5 (1.0 s clip).
	root.apply_flight_clip(_freefall_cursor(1.5))
	position = root.character_bridge.playback_position()
	expect_true(abs(float(position.get("position", -1.0)) - 0.5) < 1e-6,
			"the looping clip wraps phase_time by the clip duration")
	# Determinism: the same cursor twice ends at the same position.
	root.apply_flight_clip(_freefall_cursor(1.5))
	position = root.character_bridge.playback_position()
	expect_true(abs(float(position.get("position", -1.0)) - 0.5) < 1e-6,
			"an identical cursor ends at an identical position")
	# One-shot clip: LOOP_NONE (applied at build) holds the last frame —
	# phase_time 5.0 clamps to the duration and stays there.
	root.apply_flight_clip({
		"active": true, "phase_name": "landing", "canopy_open": true,
		"phase_time": 5.0,
	})
	expect_eq(root._applied_flight_clip, "land_chute", "landing plays land_chute")
	position = root.character_bridge.playback_position()
	expect_true(abs(float(position.get("position", -1.0)) - 1.0) < 1e-6,
			"the one-shot clip clamps phase_time to the duration (holds the last frame)")
	# Held-action clip: steering left under the open canopy switches the clip
	# (play on change) and wraps phase_time like every looping clip.
	root.apply_flight_clip({
		"active": true, "phase_name": "gliding", "canopy_open": true,
		"turn": -1, "phase_time": 2.5,
	})
	expect_eq(root._applied_flight_clip, "chute_trn_lft", "steering left plays chute_trn_lft")
	position = root.character_bridge.playback_position()
	expect_true(abs(float(position.get("position", -1.0)) - 0.5) < 1e-6,
			"the looping steering clip wraps phase_time by the clip duration")
	# Releasing the steer maps to the glide clip; the character does not carry
	# it -> the labelled skip keeps the previous applied clip (never a crash).
	root.apply_flight_clip({
		"active": true, "phase_name": "gliding", "canopy_open": true,
		"turn": 0, "phase_time": 2.5,
	})
	expect_eq(root._applied_flight_clip, "chute_trn_lft",
			"the unresolved glide clip is skipped; the steer state stays")
	# Braking takes precedence over steering, but the brake clip is unresolved
	# too -> the skip keeps the previous applied clip.
	root.apply_flight_clip({
		"active": true, "phase_name": "gliding", "canopy_open": true,
		"turn": -1, "braking": true, "phase_time": 2.5,
	})
	expect_eq(root._applied_flight_clip, "chute_trn_lft",
			"the unresolved brake clip is skipped; the steer state stays")
	# Inactive flight resets the applied clip (the on-foot driver resumes).
	root.apply_flight_clip({"active": false})
	expect_eq(root._applied_flight_clip, "", "an inactive flight resets the clip state")
	root.free()


func test_flight_clip_unresolved_is_a_labelled_skip() -> void:
	if not ClassDB.class_exists("JCCharacterBridge"):
		return  # extension not loaded; nothing to test
	var fixture := SkinnedFixture.new()
	var root := _scene_root_with_rig()
	# A character WITHOUT the flight clips: every flight clip is unresolved.
	var built: Dictionary = root.build_player_character(fixture._skl_bytes(), [],
			fixture._skinned_rbm_bytes())
	expect_eq(built.get("disposition", ""), "ok", "the synthetic character builds")
	if built.get("disposition", "") != "ok":
		root.free()
		return
	root.apply_flight_clip(_freefall_cursor(0.5))
	expect_eq(root._applied_flight_clip, "", "an unresolved clip is never applied")
	expect_eq(root._flight_clip_skip_noted, true, "the unresolved clip is noted once")
	# A second unresolved tick does not re-note (never per-tick spam).
	root.apply_flight_clip(_freefall_cursor(0.6))
	expect_eq(root._flight_clip_skip_noted, true, "the skip note stays once-per-run")
	root.free()


# --- the corpus clip resolution (opt-in) --------------------------------------------

func test_flight_clips_resolve_from_corpus() -> void:
	if OS.get_environment("JC_GAME_ROOT") == "":
		return  # corpus-gated; the synthetic tests cover the no-install path
	if not ClassDB.class_exists("JCCharacterBridge"):
		return  # extension not loaded; nothing to test
	var root := _scene_root_with_rig()
	root.initialize()  # JC_GAME_ROOT resolves the installation through the bridge
	var names: Variant = root.player_character_report.get("clip_names", null)
	if not (names is PackedStringArray):
		fail("the stand-in build reports clip_names")
		root.free()
		return
	var available: PackedStringArray = names
	# Every clip the driver can reach (the phase table + the held-action
	# clips); the unreachable census clips (freefall_trn_*, mhchute,
	# chute_detach) are not required.
	for clip_name: String in [
			"mhfreefall", "freefall_pullcord", "chute_unfolding", "chute_fwd",
			"chute_trn_lft", "chute_trn_rgt", "chute_brake", "land_chute",
	]:
		expect_true(available.has(clip_name),
				"the clip SARC record %d resolves %s into the character" % [
						JCGameRoot.FLIGHT_CLIP_SARC_RECORD_ID, clip_name])
	expect_false(root.player_character_report.has("flight_clip_fallback"),
			"the combined build (locomotion + flight clips) parses cleanly")
	root.free()
