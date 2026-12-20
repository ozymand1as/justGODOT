extends RefCounted

## W11.3 deterministic transition fade controller (playability plan W11.3).
##
## Contract:
##   Inputs: a target alpha in [0, 1] and a duration in fixed ticks; advance()
##   calls with a tick count.
##   Outputs: alpha, a linear interpolation from the alpha at fade start to the
##   target, snapped exactly to the target on the last tick. active() reports
##   whether ticks remain. Identical tick sequences produce identical alphas.
##   Errors: none by design; negative durations/ticks clamp to zero and every
##   value is clamped to [0, 1].
##   Provenance: the controller is a NATIVE composition helper. No fade
##   duration is decoded (docs/decoding-reference.md has no fade timing entry),
##   so durations are caller parameters, never claimed original values.
##   Determinism: no wall clock, no delta accumulation in floats beyond the
##   integer elapsed/duration ratio.

## Current overlay alpha (0 clear .. 1 fully black).
var alpha: float = 0.0
## Alpha when the running fade started.
var from_alpha: float = 0.0
## Alpha the running fade moves to.
var target_alpha: float = 0.0
## Duration of the running fade in fixed ticks (0 = instant).
var duration_ticks: int = 0
## Ticks already consumed by the running fade.
var elapsed_ticks: int = 0


## Starts a fade from the current alpha to `target` over `ticks` fixed ticks.
## A non-positive duration snaps immediately (deterministic instant cut).
func fade_to(target: float, ticks: int) -> void:
	target_alpha = clampf(target, 0.0, 1.0)
	from_alpha = alpha
	duration_ticks = maxi(ticks, 0)
	elapsed_ticks = 0
	if duration_ticks == 0:
		alpha = target_alpha


## Fades to fully black (alpha 1) over `ticks` ticks.
func fade_in(ticks: int) -> void:
	fade_to(1.0, ticks)


## Fades to fully clear (alpha 0) over `ticks` ticks.
func fade_out(ticks: int) -> void:
	fade_to(0.0, ticks)


## Advances the running fade by `ticks` fixed ticks and returns the new alpha.
## The final tick snaps exactly to the target (no float drift at the end).
func advance(ticks: int = 1) -> float:
	if not active():
		return alpha
	elapsed_ticks = mini(elapsed_ticks + maxi(ticks, 0), duration_ticks)
	if elapsed_ticks >= duration_ticks:
		alpha = target_alpha
	else:
		alpha = lerpf(from_alpha, target_alpha, float(elapsed_ticks) / float(duration_ticks))
	return alpha


## True while the running fade still has ticks to consume.
func active() -> bool:
	return elapsed_ticks < duration_ticks


## Jumps to an alpha and clears the running fade (state reset, not a fade).
func reset(value: float = 0.0) -> void:
	alpha = clampf(value, 0.0, 1.0)
	from_alpha = alpha
	target_alpha = alpha
	duration_ticks = 0
	elapsed_ticks = 0
