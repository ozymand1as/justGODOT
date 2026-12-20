extends "res://tests/test_case.gd"

const JCCameraRig = preload("res://scripts/camera_rig.gd")

## Tests for the W4.2 camera rig (docs/playability-plan.md W4.2): the rig
## computes a finite third-person camera pose from a synthetic snapshot, the
## FOV variants switch with state, the menu mode is a guarded idle pose and
## the rig NEVER mutates simulation state. Bare Node3D/Camera3D fixtures on
## the test SceneTree — no physics world, no installation, no corpus, no
## wall clock (the render delta is a fixed test value). The bridge-backed
## tests (camera_desired_position / camera_constants / the no-mutation gate
## over a real session) skip-guard on the extension, like test_game_bridge.gd.

const THIRD_PERSON_OFFSET := Vector3(0.9, 1.8, -3.8) # yaw 0: side +x, up, back -z


## Builds the rig over bare nodes (the main.tscn layout: Camera under
## PlayerRig; no physics colliders — the segment raycast path is guarded).
func _make_rig() -> Dictionary:
	var world := Node3D.new()
	world.name = "World3D"
	var player_rig := Node3D.new()
	player_rig.name = "PlayerRig"
	var camera := Camera3D.new()
	camera.name = "Camera"
	scene_tree.root.add_child(world)
	scene_tree.root.add_child(player_rig)
	player_rig.add_child(camera)
	var rig := JCCameraRig.new()
	scene_tree.root.add_child(rig)
	rig.bind(player_rig, camera, world, null)
	return {"rig": rig, "player_rig": player_rig, "camera": camera, "world": world}


func _free_rig(parts: Dictionary) -> void:
	(parts["rig"] as Node).free()
	(parts["player_rig"] as Node).free()
	(parts["world"] as Node).free()


## A synthetic phase-12 snapshot (the bridge Dictionary shape the rig reads).
func _snapshot(position_value: Vector3) -> Dictionary:
	return {
		"tick": 1,
		"flow": "playing",
		"substates": 0,
		"player": {
			"position": [position_value.x, position_value.y, position_value.z],
			"velocity": [0.0, 0.0, 0.0],
			"grounded": true,
			"stepped_up": false,
			"snapped_down": false,
			"blocked": false,
		},
		"state_hash": 12345,
	}


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func test_camera_position_is_finite_from_synthetic_snapshot() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	var player_rig: Node3D = parts["player_rig"]
	var camera: Camera3D = parts["camera"]

	var snapshot := _snapshot(Vector3(5.0, 2.0, -3.0))
	for _frame: int in range(120):
		rig.update_frame(snapshot, "playing", 1.0 / 60.0)

	# No physics world: the guarded raycast leaves the desired pose standing.
	expect_true(camera.global_position.is_finite(), "camera position is finite")
	expect_true(player_rig.global_position.is_finite(), "player rig position is finite")
	# The presentation lerp converges on the snapshot position.
	expect_true(
		player_rig.global_position.distance_to(Vector3(5.0, 2.0, -3.0)) < 0.01,
		"player rig converges on the snapshot position"
	)
	_free_rig(parts)


func test_camera_tracks_the_third_person_offset() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	var player_rig: Node3D = parts["player_rig"]
	var camera: Camera3D = parts["camera"]

	# Yaw/pitch zero: the fallback base pose is the decoded offset (0.9 side,
	# 1.8 up, 3.8 back at yaw 0 facing +z).
	var snapshot := _snapshot(Vector3.ZERO)
	for _frame: int in range(120):
		rig.update_frame(snapshot, "playing", 1.0 / 60.0)

	var expected := player_rig.global_position + THIRD_PERSON_OFFSET
	expect_true(
		camera.global_position.distance_to(expected) < 0.05,
		"camera rests at the third-person offset from the player"
	)
	# The camera looks at the player: its local +z axis (the camera's back)
	# points away from the target.
	var away: Vector3 = (camera.global_position - player_rig.global_position).normalized()
	var back_axis: Vector3 = camera.global_basis.z
	expect_true(back_axis.dot(away) > 0.99, "camera looks at the player rig")
	_free_rig(parts)


func test_fov_variants_switch_with_state() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	var camera: Camera3D = parts["camera"]
	var snapshot := _snapshot(Vector3.ZERO)

	rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_DEFAULT, "default FOV")

	rig.aiming = true
	rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_AIM, "aim FOV narrows")

	rig.freefall = true
	rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_FREEFALL, "freefall FOV widens (over aim)")

	rig.seated = true
	rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_SEAT, "seat FOV (W7 seam, over freefall)")

	rig.seated = false
	rig.freefall = false
	rig.aiming = false
	rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_DEFAULT, "FOV returns to default")
	_free_rig(parts)


func test_seat_camera_follows_the_snapshot() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	var camera: Camera3D = parts["camera"]

	var snapshot := _snapshot(Vector3.ZERO)
	snapshot["vehicle"] = {
		"mounted": true,
		"camera_position": [1.0, 2.0, 3.0],
		"camera_yaw": 0.0,
		"camera_pitch": 0.0,
		"gunner_clip": "using_mtd_gun.anim",
	}
	for _frame: int in range(120):
		rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_true(
		camera.global_position.distance_to(Vector3(1.0, 2.0, 3.0)) < 0.01,
		"seat camera converges on the snapshot position"
	)
	expect_eq(camera.fov, JCCameraRig.FOV_SEAT, "seat FOV while mounted")
	# Yaw 0 faces +z; the camera looks down its local -z, so -basis.z is +z.
	var forward: Vector3 = -camera.global_basis.z
	expect_true(forward.dot(Vector3(0.0, 0.0, 1.0)) > 0.99, "camera looks along the seat aim")

	# A pitched seat camera raises the look direction.
	snapshot["vehicle"] = {
		"mounted": true,
		"camera_position": [0.0, 0.0, 0.0],
		"camera_yaw": 0.0,
		"camera_pitch": 0.5,
	}
	for _frame: int in range(120):
		rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_true((-camera.global_basis.z).y > 0.4, "pitch raises the look direction")

	# Unmounted: back to the third-person orbit and the default FOV.
	snapshot["vehicle"] = {"mounted": false}
	for _frame: int in range(120):
		rig.update_frame(snapshot, "playing", 1.0 / 60.0)
	expect_eq(camera.fov, JCCameraRig.FOV_DEFAULT, "FOV returns to default after unmount")
	_free_rig(parts)


func test_menu_mode_does_not_crash() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	var player_rig: Node3D = parts["player_rig"]
	var camera: Camera3D = parts["camera"]

	# Menu flow state + empty snapshot: the idle pose (fixed offset, no
	# orbit clock), finite, looking at the player rig.
	rig.update_frame({}, "front_end", 1.0 / 60.0)
	expect_true(camera.global_position.is_finite(), "menu camera position is finite")
	expect_true(
		camera.global_position.distance_to(player_rig.global_position + JCCameraRig.MENU_OFFSET)
			< 0.001,
		"menu camera parks at the idle offset"
	)
	expect_eq(camera.fov, JCCameraRig.FOV_DEFAULT, "menu FOV stays default")

	# Playing flow state with an EMPTY snapshot also takes the menu path
	# (the first rendered frames before the first step).
	rig.update_frame({}, "playing", 1.0 / 60.0)
	expect_true(camera.global_position.is_finite(), "empty-snapshot camera is finite")

	# Unbound rig (no scene nodes): every path stays guarded.
	var bare := JCCameraRig.new()
	scene_tree.root.add_child(bare)
	bare.update_frame(_snapshot(Vector3.ONE), "playing", 1.0 / 60.0)
	expect_true(bare.player_rig == null, "unbound rig keeps null references")
	bare.free()
	_free_rig(parts)


func test_look_accumulation_clamps_pitch() -> void:
	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]

	rig.add_look(0.0, 100.0)
	expect_eq(rig.look_pitch, 1.35, "pitch clamps at the documented limit")
	rig.add_look(0.0, -200.0)
	expect_eq(rig.look_pitch, -1.35, "pitch clamps negative")
	rig.add_look(0.5, 0.0)
	expect_true(absf(rig.look_yaw - 0.5) < 0.0001, "yaw accumulates unclamped")
	_free_rig(parts)


func test_rig_never_mutates_simulation() -> void:
	# Skip-guarded: the real-session gate needs the extension.
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var booted: Dictionary = bridge.boot("")
	expect_eq(booted.get("disposition", ""), "ok", "bridge boots")
	expect_eq(bridge.menu_action("boot_complete").get("disposition", ""), "ok", "boot complete")
	expect_eq(bridge.menu_action("start_loading").get("disposition", ""), "ok", "start loading")
	expect_eq(
		bridge.menu_action("loading_complete").get("disposition", ""), "ok", "loading complete"
	)
	expect_eq(bridge.flow_state(), "playing", "session is playing")

	var stepped: Dictionary = bridge.step_input_dict({})
	expect_eq(stepped.get("disposition", ""), "ok", "one simulation step")
	var hash_before: int = bridge.state_hash()
	var snapshot: Dictionary = bridge.snapshot()

	var parts := _make_rig()
	var rig: JCCameraRig = parts["rig"]
	rig.bind(parts["player_rig"], parts["camera"], parts["world"], bridge)
	for _frame: int in range(60):
		rig.update_frame(snapshot, bridge.flow_state(), 1.0 / 60.0)

	# Presentation frames never touch the session: the hash is unchanged.
	expect_eq(bridge.state_hash(), hash_before, "rig frames never mutate the session hash")
	expect_eq(bridge.flow_state(), "playing", "rig frames never change the flow state")
	expect_true((parts["camera"] as Camera3D).global_position.is_finite(), "camera stays finite")
	_free_rig(parts)
	bridge = null


func test_bridge_camera_helpers_single_source_the_constants() -> void:
	# Skip-guarded: the static seam exposure needs the extension.
	var bridge := _bridge_or_skip()
	if bridge == null:
		return

	# camera_desired_position: the pitch = 0 third-person pose is the decoded
	# offset (0.9 side, 1.8 up, 3.8 back at yaw 0 facing +z); the first-person
	# variant sits at the eye constants (0.62 up, 0.48 back).
	var third: Vector3 = bridge.camera_desired_position(Vector3.ZERO, 0.0, 0.0, false)
	expect_true(third.distance_to(THIRD_PERSON_OFFSET) < 0.0001, "third-person pose at pitch 0")
	var first_person: Vector3 = bridge.camera_desired_position(Vector3.ZERO, 0.0, 0.0, true)
	expect_true(
		first_person.distance_to(Vector3(0.0, 0.62, -0.48)) < 0.0001,
		"first-person eye pose at pitch 0"
	)

	# camera_constants: the single-source exposure carries the decoded set
	# (the Dictionary floats are single-precision — compare with a tolerance).
	var constants: Dictionary = bridge.camera_constants()
	for key: String in [
		"up", "back", "side", "first_person_up", "first_person_back",
		"segment_margin", "min_distance", "eye_pull", "bounded_push", "max_pitch"
	]:
		expect_true(constants.has(key), "camera constants carry %s" % key)
	expect_true(absf(float(constants.get("up", 0.0)) - 1.8) < 0.0001, "up constant")
	expect_true(absf(float(constants.get("back", 0.0)) - 3.8) < 0.0001, "back constant")
	expect_true(absf(float(constants.get("side", 0.0)) - 0.9) < 0.0001, "side constant")
	expect_true(
		absf(float(constants.get("first_person_up", 0.0)) - 0.62) < 0.0001,
		"first-person up constant"
	)
	expect_true(
		absf(float(constants.get("first_person_back", 0.0)) - 0.48) < 0.0001,
		"first-person back constant"
	)
	expect_true(
		absf(float(constants.get("segment_margin", 0.0)) - 0.25) < 0.0001,
		"segment margin constant"
	)
	expect_true(
		absf(float(constants.get("min_distance", 0.0)) - 0.6) < 0.0001, "min distance constant"
	)
	expect_true(absf(float(constants.get("eye_pull", 0.0)) - 0.12) < 0.0001, "eye-pull constant")
	expect_true(
		absf(float(constants.get("bounded_push", 0.0)) - 3.5) < 0.0001, "bounded push constant"
	)
	expect_true(
		absf(float(constants.get("max_pitch", 0.0)) - 1.35) < 0.0001, "max pitch constant"
	)
	bridge = null
