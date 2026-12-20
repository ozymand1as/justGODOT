extends Control

## W11.3 pause menu (playability plan W11.3 "pause menu"; W0.6 sub-states).
##
## Contract:
##   Inputs: set_paused(value) from the game root's deterministic pause gate.
##   Outputs: a full-rect Control with a dimmed backdrop and a centred panel
##   holding Resume and Quit-to-desktop buttons; two signals,
##   resume_requested and quit_requested. The menu never changes flow state or
##   clock state itself: the root decides.
##   Errors: none by design; every node is created in ensure_built().
##   Provenance: NATIVE minimal composition. docs/decoding-reference.md has no
##   pause entry and the HUD plan (src/runtime/hud_plan.hpp) has no pause-menu
##   element, so no original pause art/layout/string exists to reproduce. This
##   is not the W11.2 front-end (frontend_pc.bl pages); it is the in-game pause
##   overlay only. Text, colours and panel geometry are labelled native.
##   Pause semantics: the project rule is "pause = input gate, not clock stop"
##   (src/runtime/game_session.hpp W0.4/W0.6 documents the pause sub-state and
##   the allowed-inputs table; WORKLOG W0.6 records the decision). The session
##   keeps ticking while paused; only input is gated. This menu therefore never
##   sets SceneTree.paused.
##   Headless-safe: plain Control/ColorRect/PanelContainer/Label/Button nodes,
##   no DisplayServer calls; grab_focus is guarded to the tree.

## Emitted when the Resume button is pressed.
signal resume_requested
## Emitted when the Save/Load button is pressed (W11.6 opens the modal).
signal save_load_requested
## Emitted when the Quit-to-desktop button is pressed.
signal quit_requested

## Native layout choices (no decoded pause-menu layout exists).
const TITLE_TEXT: String = "PAUSED"
const RESUME_TEXT: String = "RESUME"
const SAVE_LOAD_TEXT: String = "SAVE / LOAD"
const QUIT_TEXT: String = "QUIT TO DESKTOP"
const BACKDROP_COLOR := Color(0.0, 0.0, 0.0, 0.6)
const PANEL_MIN_SIZE := Vector2(280.0, 160.0)

var resume_button: Button = null
var save_load_button: Button = null
var quit_button: Button = null
var panel: PanelContainer = null
var built: bool = false


func _ready() -> void:
	mouse_filter = Control.MOUSE_FILTER_STOP
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	ensure_built()


## Builds the menu nodes once (idempotent, safe outside a scene tree).
func ensure_built() -> void:
	if built:
		return
	built = true
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	mouse_filter = Control.MOUSE_FILTER_STOP

	var backdrop := ColorRect.new()
	backdrop.name = "Backdrop"
	backdrop.mouse_filter = Control.MOUSE_FILTER_IGNORE
	backdrop.color = BACKDROP_COLOR
	backdrop.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(backdrop)

	var center := CenterContainer.new()
	center.name = "Center"
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	center.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(center)

	panel = PanelContainer.new()
	panel.name = "Panel"
	panel.custom_minimum_size = PANEL_MIN_SIZE
	center.add_child(panel)

	var lines := VBoxContainer.new()
	lines.name = "Lines"
	lines.alignment = BoxContainer.ALIGNMENT_CENTER
	panel.add_child(lines)

	var title := Label.new()
	title.name = "Title"
	title.text = TITLE_TEXT
	title.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(title)

	resume_button = Button.new()
	resume_button.name = "Resume"
	resume_button.text = RESUME_TEXT
	resume_button.pressed.connect(_on_resume_pressed)
	lines.add_child(resume_button)

	save_load_button = Button.new()
	save_load_button.name = "SaveLoad"
	save_load_button.text = SAVE_LOAD_TEXT
	save_load_button.pressed.connect(_on_save_load_pressed)
	lines.add_child(save_load_button)

	quit_button = Button.new()
	quit_button.name = "QuitToDesktop"
	quit_button.text = QUIT_TEXT
	quit_button.pressed.connect(_on_quit_pressed)
	lines.add_child(quit_button)

	visible = false


## Shows/hides the menu. The root owns the pause state; this only presents it.
func set_paused(value: bool) -> void:
	ensure_built()
	visible = value
	if value and is_inside_tree() and resume_button != null:
		resume_button.grab_focus()


func is_shown() -> bool:
	return visible


func _on_resume_pressed() -> void:
	resume_requested.emit()


func _on_save_load_pressed() -> void:
	save_load_requested.emit()


func _on_quit_pressed() -> void:
	quit_requested.emit()
