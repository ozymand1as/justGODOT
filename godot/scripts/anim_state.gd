extends RefCounted

## W3.3/W3.4 animation-cursor mapping seam (playability plan W3.3; the sim
## side is src/runtime/anim_state.hpp — the session advances the JcAnimCursor
## and carries it on the phase-12 snapshot as snapshot["anim"]).
##
## This file is the ONE place the cursor maps to clip name + seek:
##   - STATE_NAMES: the sim's JcAnimState ordinal -> stable name (mirrors
##     jc_anim_state_name; the Godot side receives both fields, so this is a
##     cross-check, not the only source).
##   - STATE_CLIPS: state name -> clip name for the player character.
##   - STATE_SEEK: state name -> "restart" | "continue" (mirrors
##     jc_anim_seek_policy_name).
##
## Provenance: LABELLED NATIVE. The decoded animation sets (.as, decoding-
## reference section 3.4) are deferred, so no decoded state->clip table
## exists; the stand-in clip names are the W3.2-verified shipped ANIM files
## resolved by name (mhstd / wk_fwd / sprnt_fwd over KC_001.skl + kc_003_lod1.
## rbm). The 3.4 evidence replaces this table without changing the seam
## shape (state + time in, clip name + wrapped seek time out).
##
## Determinism: pure functions over the snapshot's anim Dictionary — no wall
## clock, no node access. Two identical cursor streams produce identical
## clip/seek sequences.

## The JcAnimState ordinals (sim side: enum class JcAnimState : uint8_t).
## W4.5: Swim is appended at the END (ordinal 15) so every pre-W4.5 ordinal
## keeps its value (mirrors jc_anim_state_name; count 16).
const STATE_NAMES: Array[String] = [
	"idle", "walk", "run", "jump", "fall", "land", "crouch", "aim", "fire",
	"enter", "exit", "drive", "freefall", "parachute", "dead", "swim",
]

## The native state -> clip table (one place; labelled native until the 3.4
## evidence lands). A state missing from the table falls back to FALLBACK_CLIP
## (the stand-in's "everything else" clip); a producer that owns a state (W4.4
## freefall/parachute, W7 drive) refines its row when the decoded clips land.
const STATE_CLIPS: Dictionary = {
	"idle": "mhstd",
	"walk": "wk_fwd",
	"run": "sprnt_fwd",
	"jump": "mhstd",
	"fall": "mhstd",
	"land": "mhstd",
	"crouch": "mhstd",
	"aim": "mhstd",
	"fire": "mhstd",
	"enter": "mhstd",
	"exit": "mhstd",
	"drive": "mhstd",
	"freefall": "mhstd",
	"parachute": "mhstd",
	"dead": "mhstd",
	"swim": "mhstd",  # W4.5 native stand-in: no decoded swim clip evidence
	# exists (decoding-reference 3.4 deferred); W8.2 refines wade/swim rows.
}

## The stand-in's default clip (one row per state above; every state maps).
const FALLBACK_CLIP: String = "mhstd"

## The seek policies the sim's JcAnimTransition carries (state changed ->
## restart; same state -> continue). The driver mirrors the sim's decision
## from the cursor state alone: a state change restarts the clip, a held
## state keeps playing.
const SEEK_RESTART: String = "restart"
const SEEK_CONTINUE: String = "continue"

## The number of sim states (bounds-check for ordinal -> name).
const STATE_COUNT: int = 16


## The stable name of a sim state ordinal; "unknown" out of range (mirrors
## jc_anim_state_name).
static func state_name(state: int) -> String:
	if state < 0 or state >= STATE_COUNT:
		return "unknown"
	return STATE_NAMES[state]


## The clip a cursor state maps to (STATE_CLIPS with FALLBACK_CLIP; never
## empty unless the caller's table is broken).
static func clip_for_state(state_name_value: String) -> String:
	var clip: Variant = STATE_CLIPS.get(state_name_value, FALLBACK_CLIP)
	return clip if clip is String and not (clip as String).is_empty() else FALLBACK_CLIP


## W7.4 gunner pose: the mounted-gunner presentation row for a vehicle
## snapshot Dictionary (snapshot["vehicle"]). The documented shipped binding
## is the AGENT animation set's mounted-gun clip (using_mtd_gun.anim), not a
## vehicle asset; until the `.as` set decode (section 3.4) lands the character
## driver keeps playing the native "drive" stand-in row of STATE_CLIPS and the
## binding is carried as metadata. `pitch` includes the decaying recoil kick.
## Returns {} outside a mounted gunner seat (seat_kind 1 = gunner).
static func gunner_pose(vehicle: Dictionary) -> Dictionary:
	if not bool(vehicle.get("mounted", false)) or int(vehicle.get("seat_kind", -1)) != 1:
		return {}
	return {
		"clip": str(vehicle.get("gunner_clip", "")),
		"driver_clip": clip_for_state("drive"),
		"pelvis_height": float(vehicle.get("gunner_pelvis_height", 0.0)),
		"yaw": float(vehicle.get("gun_yaw", 0.0)),
		"pitch": float(vehicle.get("gun_pitch", 0.0)) + float(vehicle.get("gun_recoil", 0.0)),
		"recoil": float(vehicle.get("gun_recoil", 0.0)),
		"shots": int(vehicle.get("gun_shots", 0)),
	}


## Wraps a cursor time into a clip's [0, duration) range (the loop policy:
## linear loop, native — ANIM v2 carries no loop flags, docs section 3.2).
## duration <= 0 collapses to 0.0 (an unresolvable duration never NaNs).
static func wrap_time(time_in_state: float, duration: float) -> float:
	if duration <= 0.0:
		return 0.0
	return fmod(maxf(time_in_state, 0.0), duration)


## The seek decision for a cursor state vs the previously applied state:
## restart on a state change, continue on a held state (the sim's
## jc_anim_next invariant, mirrored; see anim_state.hpp).
static func seek_for_state(state: int, previous_state: int) -> String:
	if previous_state < 0 or state != previous_state:
		return SEEK_RESTART
	return SEEK_CONTINUE
