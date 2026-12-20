extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")
const JCInputBridge = preload("res://scripts/input_bridge.gd")
const JCTransitionFade = preload("res://scripts/transition_fade.gd")
const JCLoadingLayer = preload("res://scripts/loading_layer.gd")

## Tests for W11.3 loading/transition/pause (godot/scripts/loading_layer.gd,
## transition_fade.gd, pause_menu.gd and the game_root.gd drivers):
## - the deterministic tick-driven fade controller (exact midpoint and snap),
## - the loading overlay shown during a load and hidden after its fade-out,
## - the transition fade driving the W9.2 blackscreen element,
## - the pause gate: input is gated while the tick keeps advancing (pause is
##   an input gate, not a clock stop), unpause resumes,
## - the pause menu nodes/signals and the quit-to-desktop report.
##
## Pure GDScript: no installation and no wall clock. The session tick check is
## guarded on the native extension (it returns early in a bare checkout).


func test_transition_fade_is_deterministic_on_ticks() -> void:
	var first := JCTransitionFade.new()
	var second := JCTransitionFade.new()
	expect_false(first.active(), "a fresh controller is idle")
	first.fade_in(10)
	second.fade_in(10)
	expect_true(first.active(), "fade in runs")
	expect_eq(first.advance(5), 0.5, "half the ticks give half the alpha")
	expect_eq(second.advance(5), 0.5, "identical ticks give identical alpha")
	expect_eq(first.advance(5), 1.0, "the last tick snaps exactly to the target")
	expect_false(first.active(), "fade in completes")
	first.fade_out(4)
	expect_eq(first.advance(1), 0.75, "fade out starts from the current alpha")
	expect_eq(first.advance(5), 0.0, "overshooting ticks snap to the target")
	expect_false(first.active(), "fade out completes")
	first.reset(1.0)
	expect_eq(first.alpha, 1.0, "reset jumps to a value")
	expect_false(first.active(), "reset clears the running fade")


func test_loading_overlay_visible_then_hidden_on_ticks() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	root.begin_loading("Mission demo", 10)
	expect_true(root.is_loading(), "loading is active after begin")
	expect_true(root.loading_layer != null, "the loading overlay exists")
	if root.loading_layer == null:
		root.shutdown()
		root.free()
		return
	expect_true(root.loading_layer.visible, "the overlay is visible during the load")
	expect_eq(root.loading_layer.title_text(), "LOADING", "the title is the native loading label")
	root.set_loading_progress(4, 10)
	expect_eq(root.loading_layer.progress_text(), "Mission demo  4 / 10", "progress text")
	expect_true(absf(root.loading_layer.progress_fraction() - 0.4) < 0.0001, "progress fraction")
	expect_eq(root.loading_layer.progress_bar().value, 4.0, "the bar follows the progress")

	root.finish_loading()
	var tick_before: int = root.tick
	for _index: int in range(JCLoadingLayer.FADE_TICKS - 1):
		root.step_once(JCGameRoot.FIXED_DT)
	expect_true(root.is_loading(), "still fading one tick before the end")
	expect_true(root.loading_layer.visible, "still visible one tick before the end")
	root.step_once(JCGameRoot.FIXED_DT)
	expect_false(root.is_loading(), "the overlay is done after exactly FADE_TICKS ticks")
	expect_false(root.loading_layer.visible, "the overlay hides when the fade completes")
	expect_eq(root.tick - tick_before, JCLoadingLayer.FADE_TICKS,
			"the fade consumed exactly the fixed ticks (no wall clock)")
	root.shutdown()
	root.free()


func test_failed_mission_start_still_finishes_the_loading_overlay() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	root.game_bridge = null
	var result: Dictionary = root.begin_mission("no_such_mission")
	expect_eq(result.get("disposition", ""), "error", "mission start without a bridge is rejected")
	expect_true(root.loading_layer != null, "the loading overlay was created")
	if root.loading_layer != null:
		expect_true(root.loading_layer.loading, "the overlay starts its fade even on rejection")
		for _index: int in range(JCLoadingLayer.FADE_TICKS):
			root.step_once(JCGameRoot.FIXED_DT)
		expect_false(root.loading_layer.loading, "a rejected load never leaves the overlay stuck")
	root.shutdown()
	root.free()


func test_transition_fade_drives_the_blackscreen_element() -> void:
	var root := JCGameRoot.new()
	root.hud_layer = CanvasLayer.new()
	root.fade_to_black(10)
	for _index: int in range(5):
		root._drive_overlays()
	expect_true(absf(root.transition_fade_alpha() - 0.5) < 0.0001, "half the ticks, half black")
	for _index: int in range(5):
		root._drive_overlays()
	expect_eq(root.transition_fade_alpha(), 1.0, "fully black after the duration")
	var rect: ColorRect = null
	if root.hud_control != null:
		rect = root.hud_control.fade_rect()
	expect_true(rect != null, "the decoded blackscreen rect exists")
	if rect != null:
		expect_true(rect.visible, "the blackscreen is visible at alpha 1")
		expect_true(absf(rect.color.a - 1.0) < 0.0001, "the rect alpha follows the controller")
	root.fade_from_black(4)
	for _index: int in range(4):
		root._drive_overlays()
	expect_eq(root.transition_fade_alpha(), 0.0, "fade from black completes")
	if rect != null:
		expect_false(rect.visible, "the blackscreen hides at alpha 0")
	root.shutdown()
	if root.hud_layer != null:
		root.hud_layer.free()
	root.free()


func test_pause_gates_input_while_the_tick_keeps_advancing() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	var frame := {
		"move_x": 1.0, "move_z": -1.0, "look_pitch": 0.5, "look_yaw": -0.5,
		"actions": 1 | 8,  # jump | attack
	}
	var open: Dictionary = root.apply_pause_input(frame)
	expect_eq(open.get("move_x", 0.0), 1.0, "unpaused frames pass the axes")
	expect_eq(int(open.get("actions", 0)), 1 | 8, "unpaused frames pass the action bits")

	# Pause press: the edge toggles the gate and sends exactly one pause bit.
	var pressed: Dictionary = frame.duplicate()
	pressed["actions"] = 1 | 8 | JCGameRoot.PAUSE_ACTION_BIT
	var gated: Dictionary = root.apply_pause_input(pressed)
	expect_true(root.paused, "the pause edge toggles the gate on")
	expect_eq(gated.get("move_x", 9.0), 0.0, "move_x is gated while paused")
	expect_eq(gated.get("move_z", 9.0), 0.0, "move_z is gated while paused")
	expect_eq(gated.get("look_yaw", 9.0), 0.0, "look is gated while paused")
	expect_eq(int(gated.get("actions", 0)), JCGameRoot.PAUSE_ACTION_BIT,
			"only the pause control bit survives the gate")
	expect_true(root.pause_menu != null, "the pause menu exists")
	if root.pause_menu != null:
		expect_true(root.pause_menu.visible, "the pause menu is shown while paused")

	# The session clock keeps running: each step advances the integer tick even
	# while paused (pause is an input gate, not a clock stop).
	var tick_before: int = root.tick
	for _index: int in range(5):
		root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(root.tick - tick_before, 5, "the tick keeps advancing while paused")

	# Held pause is not a new edge; movement stays gated.
	var held: Dictionary = frame.duplicate()
	held["actions"] = 1 | 8 | JCGameRoot.PAUSE_ACTION_BIT
	var still_gated: Dictionary = root.apply_pause_input(held)
	expect_true(root.paused, "holding pause does not re-toggle")
	expect_eq(int(still_gated.get("actions", 0)), 0, "held pause sends no second pause bit")

	# Release + press again: the edge unpauses and normal input resumes.
	root.apply_pause_input(frame)
	var released: Dictionary = root.apply_pause_input(pressed)
	expect_false(root.paused, "the second edge unpauses")
	expect_eq(int(released.get("actions", 0)), 1 | 8 | JCGameRoot.PAUSE_ACTION_BIT,
			"actions pass again after unpause")
	if root.pause_menu != null:
		expect_false(root.pause_menu.visible, "the pause menu hides on resume")
	root.shutdown()
	root.free()


func test_pause_menu_nodes_and_quit_report() -> void:
	var root := JCGameRoot.new()
	root.set_paused(true)
	expect_true(root.pause_menu != null, "the pause menu is built lazily")
	if root.pause_menu == null:
		root.free()
		return
	expect_true(root.pause_menu.resume_button != null, "the Resume button exists")
	expect_true(root.pause_menu.quit_button != null, "the Quit-to-desktop button exists")
	expect_eq(str(root.pause_menu.resume_button.name), "Resume", "Resume node name")
	expect_eq(str(root.pause_menu.quit_button.name), "QuitToDesktop", "Quit node name")
	expect_true(root.pause_menu.visible, "the menu is visible while paused")
	var reported := [0]
	root.quit_requested.connect(func() -> void: reported[0] += 1)
	var quit_issued: bool = root.request_quit_to_desktop()
	expect_false(quit_issued, "no tree quit outside the scene tree (headless tests)")
	expect_eq(reported[0], 1, "the quit request is reported once")
	root.pause_menu.resume_requested.emit()
	expect_false(root.paused, "the Resume signal clears the pause state")
	root.free()


func test_input_bridge_gate_keeps_the_pause_control_bit() -> void:
	var bridge := JCInputBridge.new()
	Input.action_press("jc_move_forward")
	Input.action_press("jc_attack")
	Input.action_press("jc_pause")
	var open: Dictionary = bridge.sample_frame()
	expect_eq(open.get("move_z", 0.0), 1.0, "ungated movement passes")
	expect_eq(int(open.get("actions", 0)), 8 | 256, "ungated action bits pass")
	bridge.gated = true
	var gated: Dictionary = bridge.sample_frame()
	expect_eq(gated.get("move_z", 9.0), 0.0, "gated movement is zeroed")
	expect_eq(gated.get("move_x", 9.0), 0.0, "gated strafe is zeroed")
	expect_eq(int(gated.get("actions", 0)), 256,
			"the gate keeps only the pause control bit")
	bridge.gated = false
	var resumed: Dictionary = bridge.sample_frame()
	expect_eq(resumed.get("move_z", 0.0), 1.0, "ungating resumes input")
	Input.action_release("jc_move_forward")
	Input.action_release("jc_attack")
	Input.action_release("jc_pause")
	bridge.free()


func test_session_tick_advances_while_paused() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	if root.game_bridge == null:
		root.shutdown()
		root.free()
		return
	root.game_bridge.menu_action("boot_complete")
	root.game_bridge.menu_action("start_loading")
	root.game_bridge.menu_action("loading_complete")
	Input.action_press("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	Input.action_release("jc_pause")
	expect_true(root.paused, "the pause key edge pauses the run")
	var session_tick_before: int = int(root.game_bridge.snapshot().get("tick", -1))
	for _index: int in range(4):
		root.step_once(JCGameRoot.FIXED_DT)
	var session_tick_after: int = int(root.game_bridge.snapshot().get("tick", -1))
	expect_eq(session_tick_after - session_tick_before, 4,
			"the native session tick keeps advancing while paused")
	Input.action_press("jc_pause")
	root.step_once(JCGameRoot.FIXED_DT)
	Input.action_release("jc_pause")
	expect_false(root.paused, "a second pause edge resumes")
	root.shutdown()
	root.free()
