extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W2.9 frame-4230 capture mode (tools/capture_frame4230.gd and
## the game_root --frame4230 flag): argument parsing, the decoded camera
## placement (single source JCWorldAssembler.frame_camera_params) and the
## headless labelled skip. Rendering a real frame needs a GPU-presented frame,
## so the capture itself stays frontend: these tests never save a PNG and
## never quit the test tree.

const FRAME_EYE := Vector3(14803.628, 123.680, -13790.794)
const FRAME_FORWARD := Vector3(-0.6531, -0.7567, -0.0295)


func test_parse_frame4230_args() -> void:
	begin_test("parse_frame4230_args")
	var defaults: Dictionary = JCGameRoot.parse_frame4230_capture_args(PackedStringArray())
	expect_false(bool(defaults["enabled"]), "capture is off without the flag")
	expect_eq(String(defaults["output"]), "res://../build/frame4230_capture.png", "default output")
	expect_eq(int(defaults["warmup"]), 8, "default warm-up")
	expect_eq(defaults["size"], Vector2i(640, 480), "default size is the oracle size")
	expect_true(bool(defaults["hide_hud"]), "HUD hidden by default")
	expect_true(bool(defaults["hide_player"]), "player hidden by default")

	var bare: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230"]))
	expect_true(bool(bare["enabled"]), "bare flag enables")
	expect_eq(String(bare["output"]), "res://../build/frame4230_capture.png", "bare flag keeps default path")

	var inline: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230=build/a.png"]))
	expect_eq(String(inline["output"]), "build/a.png", "inline path")

	var separate: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230", "build/b.png"]))
	expect_eq(String(separate["output"]), "build/b.png", "separate path")

	var tuned: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray([
			"--frame4230=build/c.png",
			"--frame4230-mission=A1M1",
			"--frame4230-warmup=3",
			"--frame4230-size=1280x720",
			"--frame4230-keep-hud",
			"--frame4230-keep-player",
			"--frame4230-minimap-bake",
			"--frame4230-mask=build/c_mask.png",
			"--unrelated=1",
		]))
	expect_eq(String(tuned["mission"]), "A1M1", "mission id")
	expect_eq(int(tuned["warmup"]), 3, "warm-up override")
	expect_eq(tuned["size"], Vector2i(1280, 720), "size override")
	expect_false(bool(tuned["hide_hud"]), "keep HUD")
	expect_false(bool(tuned["hide_player"]), "keep player")
	expect_true(bool(tuned["minimap"]), "minimap capture implied")
	expect_true(bool(tuned["minimap_bake"]), "bake raster requested")
	expect_eq(String(tuned["mask_output"]), "build/c_mask.png", "mask capture path")
	var mask_default: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230-mask"]))
	expect_eq(String(mask_default["mask_output"]), "res://../build/frame4230_mask.png",
		"bare mask flag keeps the default path")
	expect_eq(String(defaults["mask_output"]), "", "mask capture is off by default")

	# Malformed values keep the defaults; negative warm-up clamps to zero.
	var malformed: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230-size=wide", "--frame4230-warmup=-4"]))
	expect_eq(malformed["size"], Vector2i(640, 480), "malformed size keeps the default")
	expect_eq(int(malformed["warmup"]), 0, "negative warm-up clamps to 0")


func test_apply_camera_matches_decoded_params() -> void:
	begin_test("apply_camera_matches_decoded_params")
	if not ClassDB.class_exists("JCWorldAssembler"):
		expect_true(true, "JCWorldAssembler not registered; skipped")
		return
	var previous: String = set_game_root("")
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		set_game_root(previous)
		return
	var instance := packed.instantiate() as JCGameRoot
	scene_tree.root.add_child(instance)
	var camera: Camera3D = instance.camera
	expect_true(camera != null, "main scene has the Camera3D")
	if camera == null:
		instance.free()
		set_game_root(previous)
		return

	var applied: Dictionary = instance.apply_frame4230_camera()
	expect_eq(String(applied.get("disposition", "")), "ok", "camera applied")
	expect_true(camera.current, "frame camera is current")
	expect_true(camera.global_position.distance_to(FRAME_EYE) < 1e-3, "decoded eye")
	expect_true(absf(camera.fov - 65.0) < 1e-6, "decoded FOV 65")
	# The camera looks along local -Z: -basis.z is the decoded forward.
	var view_forward := -camera.global_basis.z.normalized()
	expect_true(view_forward.distance_to(FRAME_FORWARD.normalized()) < 1e-4, "decoded forward")
	# The roll tilts the up axis away from world +Y (roll is -0.71 deg).
	expect_true(absf(camera.global_basis.y.y - 1.0) > 1e-6, "roll is applied")

	# Deterministic: the same call composes the same transform.
	var first: Transform3D = camera.global_transform
	var again: Dictionary = instance.apply_frame4230_camera()
	expect_eq(String(again.get("disposition", "")), "ok", "camera re-applied")
	expect_true(camera.global_transform == first, "identical transform across calls")

	# The seam reports the documented provenance and the composed transform.
	var params: Dictionary = applied.get("params", {})
	expect_eq(String(params.get("provenance", "")), "decoded", "seam provenance")
	expect_eq(int(params.get("frame", 0)), 4230, "seam frame")
	expect_true(params.has("transform"), "seam carries the transform")

	instance.free()
	set_game_root(previous)


func test_headless_capture_is_a_labelled_skip() -> void:
	begin_test("headless_capture_is_a_labelled_skip")
	if DisplayServer.get_name() != "headless":
		expect_true(true, "not headless: the skip path is covered by the headless run")
		return
	var root := JCGameRoot.new()
	scene_tree.root.add_child(root)
	var output: String = create_temp_dir("frame4230").path_join("capture.png")
	var options: Dictionary = JCGameRoot.parse_frame4230_capture_args(
		PackedStringArray(["--frame4230=" + output]))

	var prepared: Dictionary = root.prepare_frame4230_capture(options)
	expect_eq(String(prepared.get("disposition", "")), "skipped", "headless skips")
	expect_eq(String(prepared.get("reason", "")), "headless", "skip reason is headless")
	expect_true(String(prepared.get("label", "")).contains("SKIP"), "labelled skip")
	var instructions: String = String(prepared.get("instructions", ""))
	expect_true(instructions.contains("frame4230_gate.py"), "instructions name the gate")
	expect_true(instructions.contains("--reference"), "instructions name the reference")
	expect_true(instructions.contains("--headless"), "instructions explain the frontend run")

	# start_frame4230_capture with quit_when_done=false never quits the test
	# tree and never activates the capture loop.
	var started: Dictionary = root.start_frame4230_capture(options, false)
	expect_eq(String(started.get("disposition", "")), "skipped", "start reports the skip")
	expect_false(root.frame4230_capture_active, "capture loop stays inactive")
	expect_false(FileAccess.file_exists(output), "headless writes no PNG")

	# Finishing without a presented frame is an error, not a crash.
	var finished: Dictionary = root.finish_frame4230_capture()
	expect_eq(String(finished.get("disposition", "")), "error", "finish needs a presented frame")
	expect_true(String(finished.get("error", "")).contains("headless"), "finish error names headless")

	root.free()
