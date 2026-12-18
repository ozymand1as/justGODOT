extends "res://tests/test_case.gd"

## Tests for the W0.4 live input bridge + W4.1 replay source: the InputMap
## action set (project.godot), the JCInputBridge frame sampling (InputMap
## actions -> the step_input_dict Dictionary shape), the pause action wiring
## (jc_pause -> the session pause sub-state gate), the menu-mode no-sim-input
## policy and the bridge run_replay() end-to-end path (same bytes -> same
## tick/hash; perturbed byte -> diverged hash). Synthetic input only — no
## install root, no corpus, no wall clock.
##
## The bridge-dependent tests need the native extension (ClassDB class
## JCGameBridge); when it is not loaded (a bare CI checkout) they return
## early (run_tests.gd contract). The InputMap test needs no extension.

const JCGameRoot = preload("res://scripts/game_root.gd")
const JCInputBridgeScript = preload("res://scripts/input_bridge.gd")

## The full jc_* action set the input bridge consumes (project.godot).
const REQUIRED_ACTIONS: Array[String] = [
	"jc_move_forward", "jc_move_back", "jc_move_left", "jc_move_right",
	"jc_run", "jc_crouch", "jc_jump", "jc_attack", "jc_aim",
	"jc_enter_exit", "jc_use", "jc_reload", "jc_pause",
]


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


## Boots a game root straight into the Playing flow state (no mission — the
## session's test-9 semantics). The caller shuts the root down. Null when the
## extension is not loaded.
func _playing_root_or_null() -> Node:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	var root := JCGameRoot.new()
	root.initialize()
	if root.game_bridge == null:
		root.shutdown()
		root.free()
		return null
	root.game_bridge.menu_action("boot_complete")
	root.game_bridge.menu_action("start_loading")
	root.game_bridge.menu_action("loading_complete")
	return root


func test_input_map_actions_registered() -> void:
	# The project.godot InputMap carries the full jc_* action set (headless
	# tests exercise the mapping through Input.action_press, which requires
	# the actions to exist).
	for action_name: String in REQUIRED_ACTIONS:
		expect_true(InputMap.has_action(action_name), "InputMap has action %s" % action_name)


func test_sample_frame_maps_actions_to_quantized_shape() -> void:
	var bridge: Node = JCInputBridgeScript.new()
	# Neutral baseline: nothing held, no accumulated mouse motion.
	var neutral: Dictionary = bridge.sample_frame()
	expect_eq(neutral.get("move_x", 9.0), 0.0, "neutral move_x is 0")
	expect_eq(neutral.get("move_z", 9.0), 0.0, "neutral move_z is 0")
	expect_eq(neutral.get("actions", 9), 0, "neutral actions is 0")
	# Forward held: move_z is the simulation forward axis (+1, quantizes to
	# 127 by the bridge contract).
	Input.action_press("jc_move_forward")
	var forward: Dictionary = bridge.sample_frame()
	expect_eq(forward.get("move_z", 0.0), 1.0, "jc_move_forward maps to +move_z")
	expect_eq(forward.get("move_x", 0.0), 0.0, "forward does not touch move_x")
	Input.action_release("jc_move_forward")
	# Right + jump + reload: axes and bits combine (deterministic insertion
	# order over ACTION_BITS).
	Input.action_press("jc_move_right")
	Input.action_press("jc_jump")
	Input.action_press("jc_reload")
	var combined: Dictionary = bridge.sample_frame()
	expect_eq(combined.get("move_x", 0.0), 1.0, "jc_move_right maps to +move_x")
	expect_eq(combined.get("actions", 0), 1 | 128, "jump|reload action bits")
	Input.action_release("jc_move_right")
	Input.action_release("jc_jump")
	Input.action_release("jc_reload")
	# Back + left cancel out on their axes (opposite actions).
	Input.action_press("jc_move_back")
	Input.action_press("jc_move_left")
	var cancelled: Dictionary = bridge.sample_frame()
	expect_eq(cancelled.get("move_z", 0.0), -1.0, "jc_move_back maps to -move_z")
	expect_eq(cancelled.get("move_x", 0.0), -1.0, "jc_move_left maps to -move_x")
	Input.action_release("jc_move_back")
	Input.action_release("jc_move_left")
	bridge.free()


func test_pause_action_toggles_pause_substate() -> void:
	var root := _playing_root_or_null()
	if root == null:
		return
	var bridge: RefCounted = root.game_bridge
	# A plain step first: no sub-state.
	root.step_once(JCGameRoot.FIXED_DT)
	expect_eq((root.last_snapshot.get("substates", -1) & 2), 0, "no pause substate initially")
	# jc_pause held for one tick: rising edge -> pause substate on.
	Input.action_press("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	expect_ne((root.last_snapshot.get("substates", 0) & 2), 0, "jc_pause toggles pause on")
	# Held for further ticks: rising edge only — still paused, no flapping.
	root.step_once(JCGameRoot.FIXED_DT)
	expect_ne((root.last_snapshot.get("substates", 0) & 2), 0, "holding pause does not re-toggle")
	Input.action_release("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	expect_ne((root.last_snapshot.get("substates", 0) & 2), 0, "release does not toggle")
	# Pressed again: toggles back off; movement resumes afterwards.
	Input.action_press("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	Input.action_release("jc_pause")
	expect_eq((root.last_snapshot.get("substates", 0) & 2), 0, "jc_pause toggles pause off")
	Input.action_press("jc_move_forward")
	root.step_once(JCGameRoot.FIXED_DT)
	Input.action_release("jc_move_forward")
	var player: Dictionary = root.last_snapshot.get("player", {})
	var position: Array = player.get("position", [])
	expect_true(position.size() == 3 and position[2] != 0.0, "movement resumes after unpause")
	root.shutdown()
	root.free()


func test_menu_mode_sends_no_sim_input() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var root := JCGameRoot.new()
	root.initialize()
	root.game_bridge = bridge
	# Flow stays at "boot" (never advanced to Playing): pressed input must
	# not reach the session — the tick stays 0 no matter the input.
	Input.action_press("jc_move_forward")
	Input.action_press("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	Input.action_release("jc_move_forward")
	Input.action_release("jc_pause")
	expect_eq(bridge.snapshot().get("tick", -1), 0, "boot state consumes no sim input")
	# A menu flow state too: FrontEnd consumes no sim input (menus drive the
	# flow via menu_action, never via JCInputFrame).
	bridge.menu_action("boot_complete")
	root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(bridge.snapshot().get("tick", -1), 0, "front_end consumes no sim input")
	root.shutdown()
	root.free()


func test_run_replay_end_to_end() -> void:
	var first := _bridge_or_skip()
	var second := _bridge_or_skip()
	if first == null or second == null:
		return
	# One deterministic packed frame sequence (the replay file shape): axes
	# sweep, bits rotate through the W0.4 native set.
	var replay: PackedByteArray = PackedByteArray()
	for index: int in range(16):
		replay.append_array(first.pack_input_frame(
				float(index % 5 - 2) * 0.5, 1.0, 0.25, -0.125,
				1 | (1 << (4 + index % 5))))
	for bridge: RefCounted in [first, second]:
		bridge.boot("")
		bridge.menu_action("boot_complete")
		bridge.menu_action("start_loading")
		bridge.menu_action("loading_complete")
	var result: Dictionary = first.run_replay(replay)
	expect_eq(result.get("disposition", ""), "ok", "run_replay accepts a packed replay")
	expect_eq(result.get("frames_stepped", 0), 16, "run_replay steps one frame per tick")
	expect_eq(result.get("tick", 0), 16, "run_replay final tick")
	expect_ne(result.get("state_hash", 0), 0, "run_replay final hash is nonzero")
	# The same bytes on a second session give the same hash (the route bot's
	# determinism gate).
	var second_result: Dictionary = second.run_replay(replay)
	expect_eq(second_result.get("tick", 0), 16, "second replay tick")
	expect_eq(second_result.get("state_hash", 0), result.get("state_hash", 0),
			"identical replay bytes give identical hashes")
	# A perturbed frame diverges (flip the first frame's jump bit: the jump
	# changes the player trajectory, and the trajectory is what the canonical
	# hash covers — an unconsumed action bit alone would NOT diverge it).
	var perturbed: PackedByteArray = replay.duplicate()
	perturbed[0] = perturbed[0] ^ 0x01
	var diverged := _bridge_or_skip()
	diverged.boot("")
	diverged.menu_action("boot_complete")
	diverged.menu_action("start_loading")
	diverged.menu_action("loading_complete")
	var diverged_result: Dictionary = diverged.run_replay(perturbed)
	expect_eq(diverged_result.get("disposition", ""), "ok", "perturbed replay runs")
	expect_ne(diverged_result.get("state_hash", 0), result.get("state_hash", 0),
			"perturbed frame diverges the hash")
	# Gating: a session not in Playing is a structured rejection (nothing
	# stepped).
	var fresh := _bridge_or_skip()
	fresh.boot("")
	var rejected: Dictionary = fresh.run_replay(replay)
	expect_eq(rejected.get("disposition", ""), "error", "run_replay outside playing is rejected")
	expect_eq(fresh.snapshot().get("tick", 0), 0, "rejected replay steps nothing")
	# Malformed bytes are a structured rejection before the first step.
	var malformed := _bridge_or_skip()
	malformed.boot("")
	malformed.menu_action("boot_complete")
	malformed.menu_action("start_loading")
	malformed.menu_action("loading_complete")
	var bad: Dictionary = malformed.run_replay(PackedByteArray([0, 1, 2]))
	expect_eq(bad.get("disposition", ""), "error", "malformed replay bytes are rejected")
	expect_eq((bad.get("error", {}) as Dictionary).get("code", ""), "malformed",
			"malformed replay error code")


func test_game_root_replay_file_runner() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	var bridge := _bridge_or_skip()
	if bridge != null:
		root.game_bridge = bridge
		bridge.boot("")
		bridge.menu_action("boot_complete")
		bridge.menu_action("start_loading")
		bridge.menu_action("loading_complete")
		var dir_path := create_temp_dir("input_bridge_replay")
		var replay: PackedByteArray = PackedByteArray()
		replay.append_array(bridge.pack_input_frame(0.0, 1.0, 0.0, 0.0, 1 | 2))
		replay.append_array(bridge.pack_input_frame(0.5, 1.0, -0.25, 0.0, 2))
		var path := write_fixture_file(dir_path, "run.replay", replay)
		var result: Dictionary = root.run_replay_file(path)
		expect_eq(result.get("disposition", ""), "ok", "replay file runs end to end")
		expect_eq(result.get("tick", 0), 2, "replay file tick")
		# A missing file is a structured error, never a crash.
		var missing: Dictionary = root.run_replay_file(dir_path.path_join("no_such.replay"))
		expect_eq(missing.get("disposition", ""), "error", "missing replay file is an error")
		remove_tree(dir_path)
	root.shutdown()
	root.free()
