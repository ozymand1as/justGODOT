extends Node

## Camera rig (docs/playability-plan.md W4.2) — PRESENTATION ONLY.
##
## Contract:
##   Inputs: the phase-12 session snapshot Dictionary (game_root.last_snapshot,
##   read-only), the session flow-state name and the render delta; mouse
##   motion accumulated in _unhandled_input (presentation look).
##   Outputs: PlayerRig + Camera3D transforms and the Camera3D FOV, driven
##   once per RENDERED frame (update_frame — never per simulation tick).
##   Errors: none by design — missing nodes/bridge/physics world degrade to
##   the idle pose or the un-collided desired position (guarded paths never
##   fail a run).
##   Provenance: the camera CONSTANTS are decoded/native-documented values
##   (player_controller.hpp kJCCamera*, reference section 7.14) single-sourced
##   through the native bridge (JCGameBridge.camera_desired_position /
##   camera_constants); the GDScript fallback constants below mirror them ONLY
##   while the extension is not loaded. The offset composition, the segment
##   pull-in composition and the menu idle pose are labelled NATIVE
##   approximations (the original camera internals were not guest-decoded).
##
## Determinism note: the camera is presentation-only. It NEVER mutates
## simulation state — it reads the snapshot and never calls back into the
## bridge. The render delta below scales presentation smoothing only; it
## never enters JCInputFrame or the canonical hash. The simulation's stored
## look values (JCInputFrame.look_pitch/look_yaw, stored unconsumed) are the
## replay-complete record; the look accumulation here is a SECOND,
## presentation-only accumulator (the same mouse motion, quantized for the
## sim by the input bridge and accumulated raw for the camera).
##
## Later increments: W1.4 adds the player body (the segment ray must exclude
## it); W2.6 adds camera-only vegetation AABBs (the ray filter seam below);
## W4.4 freefall and W7 seats feed the FOV variant state (seams here).

## Mouse motion (pixels) -> analog look scale. Mirrors input_bridge.gd
## (presentation tuning only; labelled native).
const LOOK_SENSITIVITY: float = 0.05

## FOV variants (degrees; labelled native choices). Seat is the W7 vehicle
## seam (no vehicle exists yet — nothing sets `seated` until W7); freefall is
## the W4.4 seam (nothing sets `freefall` until freefall lands); aim mirrors
## the jc_aim input action (wired by game_root). Priority: seated > freefall
## > aiming > default (a seated camera is in a vehicle regardless of intent).
const FOV_DEFAULT: float = 75.0
const FOV_AIM: float = 60.0
const FOV_FREEFALL: float = 90.0
const FOV_SEAT: float = 70.0

## Presentation smoothing rate (exponential per-frame weight, render-side
## delta only — never simulation). Labelled native.
const SMOOTH_RATE: float = 12.0

## Menu idle pose offset from the player (native choice: the menu camera is
## IDLE — a fixed offset, no orbit clock; the original menu camera was not
## decoded). Labelled native.
const MENU_OFFSET: Vector3 = Vector3(0.0, 2.5, -5.0)

## Fallback camera constants (the player_controller.hpp kJCCamera* values,
## mirrored ONLY while the native extension is not loaded; the bridge's
## camera_constants() is the single source when it is). Labelled native.
const FALLBACK_CAMERA: Dictionary = {
	"up": 1.8,
	"back": 3.8,
	"side": 0.9,
	"segment_margin": 0.25,
	"min_distance": 0.6,
	"eye_pull": 0.12,
	"bounded_push": 3.5,
	"max_pitch": 1.35,
}

## Scene-node references (bound by game_root; null keeps every path guarded).
var player_rig: Node3D = null
var camera: Camera3D = null
var world_3d: Node3D = null

## The native game bridge (optional: camera_desired_position /
## camera_constants). Null without the extension — the fallback constants
## and the pitch-less base pose take over.
var game_bridge: RefCounted = null

## Presentation look accumulation (radians; the sim's stored look values are
## the replay-complete record — see the header note).
var look_yaw: float = 0.0
var look_pitch: float = 0.0

## FOV variant state (W4.4 freefall / W7 seat seams; game_root wires aim).
var aiming: bool = false
var freefall: bool = false
var seated: bool = false

var _camera_constants: Dictionary = FALLBACK_CAMERA


## Binds the scene nodes and the optional bridge. Safe to call again (the
## constants re-resolve from the bridge when present).
func bind(p_player_rig: Node3D, p_camera: Camera3D, p_world_3d: Node3D, p_bridge: RefCounted) -> void:
	player_rig = p_player_rig
	camera = p_camera
	world_3d = p_world_3d
	game_bridge = p_bridge
	if game_bridge != null and game_bridge.has_method("camera_constants"):
		_camera_constants = game_bridge.camera_constants()
	else:
		_camera_constants = FALLBACK_CAMERA


## Adds presentation look (radians; yaw right-positive, pitch up-positive —
## the input_bridge.gd convention). The pitch clamps to the documented limit
## (the bridge seam's kJCCameraMaxPitch).
func add_look(yaw_delta: float, pitch_delta: float) -> void:
	look_yaw += yaw_delta
	var max_pitch: float = float(_camera_constants.get("max_pitch", 1.35))
	look_pitch = clampf(look_pitch + pitch_delta, -max_pitch, max_pitch)


func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventMouseMotion:
		var motion: InputEventMouseMotion = event
		add_look(motion.relative.x * LOOK_SENSITIVITY, -motion.relative.y * LOOK_SENSITIVITY)


## One presentation frame (call per RENDERED frame, never per simulation
## tick). `snapshot` is the phase-12 Dictionary (read-only; empty keeps the
## menu path), `flow_state` the session flow-state name (anything other than
## "playing" is the menu path) and `delta` the render delta (presentation
## smoothing only — it never enters the simulation).
func update_frame(snapshot: Dictionary, flow_state: String, delta: float) -> void:
	if player_rig == null or camera == null:
		return
	if flow_state != "playing" or snapshot.is_empty():
		_update_menu()
		return
	_update_playing(snapshot, delta)


func _update_playing(snapshot: Dictionary, delta: float) -> void:
	var player: Dictionary = snapshot.get("player", {})
	var position_value: Array = player.get("position", [0.0, 0.0, 0.0])
	if position_value.size() != 3:
		return
	var target := Vector3(
		float(position_value[0]), float(position_value[1]), float(position_value[2])
	)
	if not target.is_finite():
		return

	# Exponential presentation smoothing (render-side delta only; the rig
	# never writes simulation state).
	var weight: float = clampf(1.0 - exp(-SMOOTH_RATE * maxf(delta, 0.0)), 0.0, 1.0)
	player_rig.global_position = player_rig.global_position.lerp(target, weight)

	# W7.2 seat camera: while the snapshot reports a mounted vehicle seat the
	# rig follows the seat camera read-out (position/yaw/pitch solved in the
	# C++ mount state) instead of the third-person orbit. Presentation only.
	var vehicle: Dictionary = snapshot.get("vehicle", {})
	if bool(vehicle.get("mounted", false)):
		_apply_seat_camera(vehicle, weight)
		_update_fov(true)
		return

	# Third-person pose: the bridge helper single-sources the constants; the
	# fallback mirrors the decoded base pose (pitch-less, labelled native).
	var reference := player_rig.global_position
	var desired := _desired_camera_position(reference)
	desired = _segment_pull_in(reference, desired)
	camera.global_position = camera.global_position.lerp(desired, weight)
	_look_at_player()
	_update_fov()


## Applies one seat camera read-out (snapshot["vehicle"]): the smoothed camera
## position and the aim orientation (yaw around +Y, pitch up-positive; the
## camera looks along that direction). Guarded: a malformed block leaves the
## camera untouched.
func _apply_seat_camera(vehicle: Dictionary, weight: float) -> void:
	var position_value: Array = vehicle.get("camera_position", [])
	if position_value.size() != 3:
		return
	var target := Vector3(
		float(position_value[0]), float(position_value[1]), float(position_value[2])
	)
	if not target.is_finite():
		return
	camera.global_position = camera.global_position.lerp(target, weight)
	var yaw := float(vehicle.get("camera_yaw", 0.0))
	var pitch := float(vehicle.get("camera_pitch", 0.0))
	var forward := Vector3(
		sin(yaw) * cos(pitch), sin(pitch), cos(yaw) * cos(pitch)
	)
	if forward.length_squared() < 0.000001:
		return
	camera.look_at(camera.global_position + forward, Vector3.UP)


func _update_menu() -> void:
	# Menu idle pose (native choice: no orbit clock — the original menu
	# camera was not decoded). The camera parks at a fixed offset from the
	# player rig and looks at it; the FOV stays at the default.
	camera.global_position = player_rig.global_position + MENU_OFFSET
	_look_at_player()
	camera.fov = FOV_DEFAULT


## The desired third-person camera position for the reference point (the
## bridge helper when the extension is loaded; the pitch-less base pose
## fallback otherwise — both single-source the kJCCamera* constants).
func _desired_camera_position(reference: Vector3) -> Vector3:
	if game_bridge != null and game_bridge.has_method("camera_desired_position"):
		var desired: Vector3 = game_bridge.camera_desired_position(
			reference, look_yaw, look_pitch, false
		)
		if desired.is_finite():
			return desired
	# Fallback: the decoded base pose (yaw = 0 faces +z; the pitch orbit is
	# the bridge seam's native composition — the fallback is pitch-less).
	var constants := _camera_constants
	var sin_yaw := sin(look_yaw)
	var cos_yaw := cos(look_yaw)
	var forward := Vector3(sin_yaw, 0.0, cos_yaw)
	var right := Vector3(cos_yaw, 0.0, -sin_yaw)
	return (
		reference
		- forward * float(constants.get("back", 3.8))
		+ right * float(constants.get("side", 0.9))
		+ Vector3(0.0, float(constants.get("up", 1.8)), 0.0)
	)


## Segment collision pull-in (labelled native composition over the decoded
## constants): a ray from the player reference to the desired camera position
## against the World3D colliders; on a hit the camera pulls in behind the
## blocker by the segment margin + eye-pull, the pull is bounded by
## bounded_push and floored at min_distance. Headless-guarded: without a
## physics world or space state (bare test rigs, headless CI) the desired
## position stands — the raycast never fails a run.
##
## Vegetation filter (W2.6 seam): camera-only vegetation AABBs will mask
## vegetation hits here (the ray's exclude/collision layers) — seam comment
## only for now; no player body exists yet either (W1.4 adds it; the ray
## must exclude it then).
func _segment_pull_in(origin: Vector3, desired: Vector3) -> Vector3:
	var to_camera := desired - origin
	var length := to_camera.length()
	if length < 0.0001:
		return desired
	var direction := to_camera / length

	var world: World3D = player_rig.get_world_3d()
	if world == null:
		return desired
	var space := world.direct_space_state
	if space == null:
		return desired
	var parameters := PhysicsRayQueryParameters3D.create(origin, origin + direction * length)
	var hit: Dictionary = space.intersect_ray(parameters)
	if hit.is_empty():
		return desired

	var hit_position: Vector3 = hit.get("position", origin)
	var hit_distance: float = origin.distance_to(hit_position)
	var candidate: float = hit_distance - float(_camera_constants.get("segment_margin", 0.25))
	candidate -= float(_camera_constants.get("eye_pull", 0.12))
	var pull: float = maxf(0.0, length - candidate)
	pull = minf(pull, float(_camera_constants.get("bounded_push", 3.5)))
	var final_distance := length - pull
	final_distance = maxf(final_distance, float(_camera_constants.get("min_distance", 0.6)))
	return origin + direction * final_distance


func _look_at_player() -> void:
	# The camera looks along its local -z; skip the degenerate coincide case
	# (the first frame before the player rig has moved).
	var to_player := player_rig.global_position - camera.global_position
	if to_player.length_squared() < 0.000001:
		return
	camera.look_at(player_rig.global_position, Vector3.UP)


func _update_fov(seat_mounted: bool = false) -> void:
	# Priority: seated (W7: a mounted vehicle seat or the manual seam flag) >
	# freefall (W4.4) > aiming > default.
	if seat_mounted or seated:
		camera.fov = FOV_SEAT
	elif freefall:
		camera.fov = FOV_FREEFALL
	elif aiming:
		camera.fov = FOV_AIM
	else:
		camera.fov = FOV_DEFAULT
