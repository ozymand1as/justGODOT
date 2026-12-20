extends Control

## W11.3 loading overlay (playability plan W11.3 "loading screen").
##
## Contract:
##   Inputs: begin_loading(subject, total_steps), set_progress(done, total),
##   finish_loading(fade_ticks) and advance(ticks) from the fixed-tick driver.
##   Outputs: a full-rect Control overlay with a title, a progress read-out and
##   a progress bar. It stays visible from begin_loading until its tick-driven
##   fade-out reaches alpha 0, then hides itself. loading/progress_fraction are
##   the observable state.
##   Errors: none by design. A missing ProgressBar child is impossible after
##   ensure_built(); progress with total <= 0 stays indeterminate (the bar keeps
##   its minimum value, the label shows the subject only).
##   Provenance: NATIVE minimal composition. docs/decoding-reference.md has no
##   loading-screen entry and the HUD plan (src/runtime/hud_plan.hpp) has no
##   loading element, so no original loading art/layout exists to reproduce.
##   The black backdrop, centred text block and bar geometry are labelled native
##   choices, never claimed original layout numbers.
##   Determinism: the fade runs on fixed ticks through transition_fade.gd
##   (no wall clock, no delta accumulation). Headless-safe: plain Control/
##   ColorRect/Label/ProgressBar nodes, no DisplayServer calls.

const JCTransitionFade = preload("res://scripts/transition_fade.gd")

## Native fade-out duration in fixed ticks: 24 ticks = 0.2 s at 120 Hz.
const FADE_TICKS: int = 24
## Native progress-bar size (no decoded loading layout exists).
const BAR_SIZE := Vector2(320.0, 16.0)

## True from begin_loading until the fade-out completes.
var loading: bool = false
## Loading subject (mission id / world name) kept verbatim.
var subject: String = ""
## Steps reported by the last set_progress() call.
var done_steps: int = 0
var total_steps: int = 0

var _fade := JCTransitionFade.new()
var _backdrop: ColorRect = null
var _title: Label = null
var _progress: Label = null
var _bar: ProgressBar = null


func _ready() -> void:
	mouse_filter = Control.MOUSE_FILTER_IGNORE
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	ensure_built()


## Builds the overlay nodes once (idempotent, safe outside a scene tree).
func ensure_built() -> void:
	if _backdrop != null:
		return
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	mouse_filter = Control.MOUSE_FILTER_IGNORE
	_backdrop = ColorRect.new()
	_backdrop.name = "Backdrop"
	_backdrop.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_backdrop.color = Color(0.0, 0.0, 0.0, 1.0)
	_backdrop.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(_backdrop)

	var center := CenterContainer.new()
	center.name = "Center"
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	center.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(center)

	var panel := PanelContainer.new()
	panel.name = "Panel"
	panel.mouse_filter = Control.MOUSE_FILTER_IGNORE
	center.add_child(panel)

	var lines := VBoxContainer.new()
	lines.name = "Lines"
	lines.mouse_filter = Control.MOUSE_FILTER_IGNORE
	panel.add_child(lines)

	_title = Label.new()
	_title.name = "Title"
	_title.text = "LOADING"
	_title.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(_title)

	_progress = Label.new()
	_progress.name = "Progress"
	_progress.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(_progress)

	_bar = ProgressBar.new()
	_bar.name = "Bar"
	_bar.custom_minimum_size = BAR_SIZE
	_bar.min_value = 0.0
	_bar.max_value = 1.0
	_bar.value = 0.0
	_bar.show_percentage = false
	lines.add_child(_bar)

	visible = false
	modulate.a = 0.0


## Shows the overlay at full opacity for a new load.
func begin_loading(subject_name: String, total: int = 0) -> void:
	ensure_built()
	loading = true
	subject = subject_name
	_fade.reset(1.0)
	modulate.a = 1.0
	visible = true
	set_progress(0, total)


## Reports load progress. total <= 0 is indeterminate: the bar stays at its
## minimum and the label shows the subject only.
func set_progress(done: int, total: int) -> void:
	ensure_built()
	done_steps = maxi(done, 0)
	total_steps = maxi(total, 0)
	if total_steps > 0:
		done_steps = mini(done_steps, total_steps)
		_bar.max_value = float(total_steps)
		_bar.value = float(done_steps)
		_progress.text = "%s  %d / %d" % [subject, done_steps, total_steps]
	else:
		_bar.max_value = 1.0
		_bar.value = 0.0
		_progress.text = subject


## Starts the tick-driven fade-out (the overlay hides when it completes).
## fade_ticks <= 0 hides immediately.
func finish_loading(fade_ticks: int = FADE_TICKS) -> void:
	if not loading:
		return
	if fade_ticks <= 0:
		_fade.reset(0.0)
		modulate.a = 0.0
		_complete()
		return
	_fade.fade_out(fade_ticks)


## Advances the fade-out by `ticks` fixed ticks. A no-op while not loading or
## while the overlay is fully shown with no fade running.
func advance(ticks: int = 1) -> void:
	if not loading:
		return
	if not _fade.active():
		return
	_fade.advance(ticks)
	modulate.a = _fade.alpha
	if _fade.alpha <= 0.0 and not _fade.active():
		_complete()


func _complete() -> void:
	loading = false
	visible = false


## Fraction in [0, 1] of the reported load (0 when indeterminate).
func progress_fraction() -> float:
	if total_steps <= 0:
		return 0.0
	return clampf(float(done_steps) / float(total_steps), 0.0, 1.0)


func title_text() -> String:
	return _title.text if _title != null else ""


func progress_text() -> String:
	return _progress.text if _progress != null else ""


func progress_bar() -> ProgressBar:
	return _bar
