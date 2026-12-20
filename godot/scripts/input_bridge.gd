extends Node

## Live input bridge (docs/playability-plan.md W0.4/W4.1).
##
## Contract:
##   Inputs: Godot InputMap actions (the jc_* actions in project.godot) and
##   mouse motion events accumulated between physics ticks.
##   Outputs: one frame Dictionary per sample_frame() call —
##   {move_x, move_z, look_pitch, look_yaw: float, actions: int} — in the
##   exact shape JCGameBridge.step_input_dict quantizes (the bridge owns the
##   lroundf(v * 127) contract; this file NEVER hand-packs bytes).
##   Errors: none by design — missing input reads as neutral (0 / not held).
##   Provenance: the action -> bit mapping mirrors the native JCInputAction*
##   set (player_controller.hpp, labelled native). Axis convention: move_z is
##   the simulation forward axis (camera yaw 0 faces +z, player_controller.hpp
##   camera comment), so jc_move_forward maps to +move_z; move_x is world +x
##   (jc_move_right maps to +move_x). Look: mouse motion is accumulated in
##   _unhandled_input and consumed once per physics tick (deterministic per
##   tick count: the same number of samples with the same events produces the
##   same frames); yaw is right-positive, pitch is up-positive. The live
##   mouse path is FRONTEND ONLY viability — replay and headless tests inject
##   frames directly, so no wall clock and no frame-rate dependence enters
##   the simulation.

## Action name -> JCInputFrame action bit (the native set, player_controller.hpp).
## Dictionary iteration order is insertion order (Godot 4 guarantee), so the
## assembled bitmask is deterministic.
const ACTION_BITS: Dictionary = {
	"jc_jump": 1,        # kJCInputActionJump
	"jc_run": 2,         # kJCInputActionRun
	"jc_crouch": 4,      # kJCInputActionCrouch
	"jc_attack": 8,      # kJCInputActionAttack
	"jc_aim": 16,        # kJCInputActionAim
	"jc_enter_exit": 32, # kJCInputActionEnterExit (F)
	"jc_use": 64,        # kJCInputActionUse (E; parachute deploy/use)
	"jc_reload": 128,    # kJCInputActionReload
	"jc_pause": 256,     # kJCInputActionPause (session control bit)
	"jc_switch_weapon": 512, # kJCInputActionSwitchWeapon (W6.2)
	"jc_melee": 1024,    # kJCInputActionMelee (W6.2)
}

## Mouse motion (pixels) -> analog look scale. Frontend tuning only: the
## quantized frame is what the simulation sees (labelled native).
const LOOK_SENSITIVITY: float = 0.05

## The pause input gate (W0.6/W11.3). While true, sample_frame() zeroes the
## analog axes and every action bit EXCEPT the pause bit (the session control
## bit; the native pause policy in game_session.hpp consumes it before the
## allowed-inputs filter so a paused session can still unpause). The root sets
## this from its deterministic pause state; it is not a clock stop.
var gated: bool = false

## Mouse motion accumulated since the last sample_frame() (consumed once per
## physics tick; see the header comment for the determinism note).
var _look_accum_x: float = 0.0
var _look_accum_y: float = 0.0


func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventMouseMotion:
		_look_accum_x += (event as InputEventMouseMotion).relative.x
		_look_accum_y += (event as InputEventMouseMotion).relative.y


## Builds this tick's frame Dictionary (the step_input_dict shape). Neutral
## (all zeros / 0 bits) when nothing is held; the accumulated mouse motion is
## consumed (reset to zero) on every call. While `gated` (paused), the axes and
## every action bit except jc_pause are dropped (the W0.6 pause gate).
func sample_frame() -> Dictionary:
	var move_x: float = Input.get_action_strength("jc_move_right") \
			- Input.get_action_strength("jc_move_left")
	var move_z: float = Input.get_action_strength("jc_move_forward") \
			- Input.get_action_strength("jc_move_back")
	var look_yaw: float = _look_accum_x * LOOK_SENSITIVITY
	var look_pitch: float = -_look_accum_y * LOOK_SENSITIVITY
	_look_accum_x = 0.0
	_look_accum_y = 0.0
	var action_bits: int = 0
	for action_name: String in ACTION_BITS:
		if Input.is_action_pressed(action_name):
			action_bits |= ACTION_BITS[action_name]
	if gated:
		move_x = 0.0
		move_z = 0.0
		look_yaw = 0.0
		look_pitch = 0.0
		action_bits &= ACTION_BITS["jc_pause"]
	return {
		"move_x": move_x,
		"move_z": move_z,
		"look_pitch": look_pitch,
		"look_yaw": look_yaw,
		"actions": action_bits,
	}


## Drops any accumulated mouse motion (flow-state changes, replay handoff).
func reset() -> void:
	_look_accum_x = 0.0
	_look_accum_y = 0.0
