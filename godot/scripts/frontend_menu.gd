extends Control

const JCFrontendSettings = preload("res://scripts/frontend_settings.gd")

## W11.2 front-end menu layer (playability plan W11.2) + W11.5 mission
## complete/fail screens.
##
## Contract:
##   Inputs: configure(plan, art) with the JCGameBridge.frontend_plan() report
##   (src/runtime/frontend_plan.hpp) and the frontend_art() resources; runtime
##   data through set_slots()/set_missions()/set_can_continue()/set_hud_on().
##   Outputs: one Control per page (Main, Options, SaveLoad, Missions, General,
##   Hud, Video, Audio, Controls) positioned from the authored frontend_pc.bl
##   fractions (16:9 viewport), one row Button per plan item (dynamic rows
##   expanded from the runtime data), and the mission result overlay
##   (complete/failed banner + Retry / Next mission / Continue). Signals:
##   play_requested, continue_requested, quit_requested,
##   mission_requested(id), slot_save_requested(slot), slot_load_requested(slot),
##   setting_adjusted(id, delta), settings_reset(page), page_changed(page),
##   retry_requested, next_mission_requested, result_continue_requested.
##   The menu never starts a mission, touches a save file or changes session
##   flow itself: game_root.gd forwards the signals.
##   Errors: no path throws. Without the extension/content the plan falls back
##   to a labelled native page table; a missing font falls back to the theme
##   font; missing art leaves the plain backdrop.
##   Provenance: anchors/titles/rows come from the decoded frontend_pc.bl plan
##   when available; the Missions page, BACK rows and controls bindings are
##   native and labelled in the plan report. Settings values follow
##   frontend_settings.gd (W14.27): the authored CGuiRadioBtnGrp option lists
##   and CGuiSpinner steps are decoded, the default and the value semantics are
##   native (the shipped layout carries no selected value and the original's
##   effect per option is undecoded). The menu cycles values and emits
##   setting_adjusted/hud_toggled; persistence and application stay in
##   game_root.gd.
##   Headless-safe: plain Control/ColorRect/TextureRect/Label/Button nodes, no
##   DisplayServer calls; grab_focus is guarded to the tree.
##   Determinism: rows follow the plan order and the caller's slot/mission
##   order; no wall clock is read.

## Emitted when the PLAY row starts a mission.
signal play_requested
## Emitted when the CONTINUE row resumes a checkpoint.
signal continue_requested
## Emitted when the QUIT row (or Back on Main) asks to leave.
signal quit_requested
## Emitted when one mission row is chosen.
signal mission_requested(mission_id: String)
## Emitted when a slot row is chosen in SAVE mode.
signal slot_save_requested(slot: int)
## Emitted when a slot row is chosen in LOAD mode.
signal slot_load_requested(slot: int)
## Emitted when a setting row changes (the value already moved in the model).
signal setting_adjusted(setting_id: int, delta: int)
## Emitted when the Options GAME HUD row toggles the HUD master switch.
signal hud_toggled(enabled: bool)
## Emitted when a page's default-settings row is chosen.
signal settings_reset(page: String)
## Emitted after a page switch.
signal page_changed(page: String)
## Mission result actions (W11.5).
signal retry_requested
signal next_mission_requested
signal result_continue_requested

## The page order of the reference front end (MenuPage).
const PAGE_ORDER: Array[String] = [
	"main", "options", "saveload", "missions", "general", "hud", "video", "audio", "controls",
]
## Page -> node suffix (PageMain, PageOptions, ...).
const PAGE_NODE_NAMES: Dictionary = {
	"main": "Main",
	"options": "Options",
	"saveload": "SaveLoad",
	"missions": "Missions",
	"general": "General",
	"hud": "Hud",
	"video": "Video",
	"audio": "Audio",
	"controls": "Controls",
}
## Back target when the plan is unavailable (mirrors frontend_plan.cpp).
const BACK_TARGETS: Dictionary = {
	"main": "",
	"options": "main",
	"saveload": "main",
	"missions": "main",
	"general": "options",
	"hud": "options",
	"video": "options",
	"audio": "options",
	"controls": "options",
}
## Native fallback titles (used only when no plan title resolved).
const FALLBACK_TITLES: Dictionary = {
	"main": "MAIN MENU",
	"options": "SETTINGS",
	"saveload": "LOAD GAME",
	"missions": "SELECT MISSION",
	"general": "GENERAL SETTINGS",
	"hud": "HUD SETTINGS",
	"video": "VIDEO SETTINGS",
	"audio": "AUDIO SETTINGS",
	"controls": "CONTROLS",
}
## Native fallback rows: only used when the bridge plan is absent (bare
## checkout), so every page stays navigable without the extension.
const FALLBACK_ITEMS: Dictionary = {
	"main": [
		{"id": "main.play", "label": "PLAY / NEW GAME", "action": "play"},
		{"id": "main.missions", "label": "SELECT MISSION", "action": "select_mission", "target": "missions"},
		{"id": "main.continue", "label": "CONTINUE", "action": "continue"},
		{"id": "main.saveload", "label": "SAVE / LOAD", "action": "saveload", "target": "saveload"},
		{"id": "main.options", "label": "OPTIONS", "action": "options", "target": "options"},
		{"id": "main.quit", "label": "QUIT", "action": "quit"},
	],
	"options": [
		{"id": "options.general", "label": "GENERAL", "action": "open_general", "target": "general"},
		{"id": "options.hud", "label": "HUD", "action": "open_hud", "target": "hud"},
		{"id": "options.video", "label": "VIDEO", "action": "open_video", "target": "video"},
		{"id": "options.audio", "label": "AUDIO", "action": "open_audio", "target": "audio"},
		{"id": "options.controls", "label": "CONTROLS", "action": "open_controls", "target": "controls"},
		{"id": "options.hud_master", "label": "GAME HUD", "action": "toggle_hud"},
		{"id": "options.back", "label": "BACK", "action": "back"},
	],
	"saveload": [
		{"id": "saveload.mode", "label": "MODE: SAVE", "action": "toggle_slot_mode"},
		{"id": "saveload.slot", "label": "SLOT", "action": "save_slot", "dynamic": true},
		{"id": "saveload.back", "label": "BACK", "action": "back"},
	],
	"missions": [
		{"id": "missions.mission", "label": "MISSION", "action": "play_mission", "dynamic": true},
		{"id": "missions.back", "label": "BACK", "action": "back"},
	],
	"general": [
		{"id": "general.row0", "label": "ACTION CAMERA", "action": "adjust_setting", "setting_id": 4},
		{"id": "general.row1", "label": "SUBTITLES", "action": "adjust_setting", "setting_id": 5},
		{"id": "general.row2", "label": "INVERT UP/DOWN", "action": "adjust_setting", "setting_id": 6},
		{"id": "general.row3", "label": "DEFAULT SETTINGS", "action": "reset_settings"},
		{"id": "general.back", "label": "BACK", "action": "back"},
	],
	"hud": [
		{"id": "hud.row0", "label": "HEALTH BAR", "action": "adjust_setting", "setting_id": 8},
		{"id": "hud.row1", "label": "WEAPON SELECTOR", "action": "adjust_setting", "setting_id": 9},
		{"id": "hud.row2", "label": "OBJECTIVE INFO", "action": "adjust_setting", "setting_id": 10},
		{"id": "hud.row3", "label": "ACTION ICONS", "action": "adjust_setting", "setting_id": 21},
		{"id": "hud.row4", "label": "MINIMAP", "action": "adjust_setting", "setting_id": 11},
		{"id": "hud.row5", "label": "DEFAULT SETTINGS", "action": "reset_settings"},
		{"id": "hud.back", "label": "BACK", "action": "back"},
	],
	"video": [
		{"id": "video.row0", "label": "POST EFFECTS", "action": "adjust_setting", "setting_id": 20},
		{"id": "video.row1", "label": "HEAT HAZE", "action": "adjust_setting", "setting_id": 15},
		{"id": "video.row2", "label": "MOTION BLUR", "action": "adjust_setting", "setting_id": 3},
		{"id": "video.row3", "label": "SCREEN RESOLUTION", "action": "adjust_setting", "setting_id": 14},
		{"id": "video.row4", "label": "TEXTURE RESOLUTION", "action": "adjust_setting", "setting_id": 19},
		{"id": "video.row5", "label": "TERRAIN DETAIL", "action": "adjust_setting", "setting_id": 18},
		{"id": "video.row6", "label": "WATER QUALITY", "action": "adjust_setting", "setting_id": 16},
		{"id": "video.row7", "label": "SCENE COMPLEXITY", "action": "adjust_setting", "setting_id": 17},
		{"id": "video.row8", "label": "DEFAULT SETTINGS", "action": "reset_settings"},
		{"id": "video.back", "label": "BACK", "action": "back"},
	],
	"audio": [
		{"id": "audio.row0", "label": "MUSIC VOLUME", "action": "adjust_setting", "setting_id": 1},
		{"id": "audio.row1", "label": "DIALOGUE VOLUME", "action": "adjust_setting", "setting_id": 0},
		{"id": "audio.row2", "label": "EFFECTS VOLUME", "action": "adjust_setting", "setting_id": 2},
		{"id": "audio.back", "label": "BACK", "action": "back"},
	],
	"controls": [
		{"id": "controls.bind0", "label": "MOVE  W A S D", "action": "none"},
		{"id": "controls.bind1", "label": "LOOK  MOUSE", "action": "none"},
		{"id": "controls.bind2", "label": "JUMP  SPACE", "action": "none"},
		{"id": "controls.bind3", "label": "FIRE  LEFT MOUSE", "action": "none"},
		{"id": "controls.bind4", "label": "PAUSE  ESC", "action": "none"},
		{"id": "controls.back", "label": "BACK", "action": "back"},
	],
}
## Native result banner labels (no shipped mission-complete string exists).
const RESULT_COMPLETE_TEXT: String = "MISSION COMPLETE"
const RESULT_FAILED_TEXT: String = "MISSION FAILED"
const RESULT_RETRY_TEXT: String = "RETRY"
const RESULT_NEXT_TEXT: String = "NEXT MISSION"
const RESULT_CONTINUE_TEXT: String = "CONTINUE"
const BACKDROP_COLOR := Color(0.0, 0.0, 0.0, 0.55)
const RESULT_DIM_COLOR := Color(0.0, 0.0, 0.0, 0.7)
const NATIVE_SELECTED_COLOR := Color(0.97, 0.84, 0.46, 1.0)
const NATIVE_UNSELECTED_COLOR := Color(0.85, 0.89, 0.91, 0.6)
const DESIGN_SIZE := Vector2(1280.0, 720.0)

## The plan report (JCGameBridge.frontend_plan).
var plan: Dictionary = {}
## W11.5 result screen labels from the plan ("result" Dictionary; the native
## constants above are the no-plan fallback).
var result_labels: Dictionary = {}
## Art resources: textures (authored basename -> Texture2D) and fonts
## (font_pda / font_pda_small -> Font).
var art_textures: Dictionary = {}
var fonts: Dictionary = {}
## Current page name and selected row.
var current_page: String = "main"
var selected: int = 0
## Save/load page state: 0 save, 1 load.
var slot_mode: int = 0
## Runtime rows (bridge order preserved).
var slots: Array = []
var missions: Array = []
var can_continue: bool = false
var hud_on: bool = true
## UI setting values: setting id -> option index (mirror of the model).
var setting_indices: Dictionary = {}
## UI spinner values: setting id -> fraction (mirror of the model).
var setting_fractions: Dictionary = {}
## The W14.27 settings model (page -> item -> type/range/default/provenance).
var _settings: JCFrontendSettings = JCFrontendSettings.new()
## Mission result overlay state.
var result_visible: bool = false
var result_outcome: String = ""
var result_mission: String = ""
var result_next: String = ""
var built: bool = false
## Page -> page root Control; page -> Array[Button]; page -> Array[Dictionary].
var page_nodes: Dictionary = {}
var row_buttons: Dictionary = {}
var row_data: Dictionary = {}
var result_overlay: Control = null
var result_banner: Label = null
var result_detail: Label = null
var result_retry: Button = null
var result_next_button: Button = null
var result_continue: Button = null
var notice_label: Label = null


func _ready() -> void:
	mouse_filter = Control.MOUSE_FILTER_STOP
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	ensure_built()


func _notification(what: int) -> void:
	if what == NOTIFICATION_RESIZED and built:
		_layout_all()


## Builds the node tree once (idempotent, safe outside the scene tree).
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

	var background := TextureRect.new()
	background.name = "Background"
	background.mouse_filter = Control.MOUSE_FILTER_IGNORE
	background.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
	background.stretch_mode = TextureRect.STRETCH_KEEP_ASPECT_COVERED
	background.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(background)

	var pages := Control.new()
	pages.name = "Pages"
	pages.mouse_filter = Control.MOUSE_FILTER_IGNORE
	pages.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	add_child(pages)

	for page_name: String in PAGE_ORDER:
		var page_root := Control.new()
		page_root.name = "Page" + String(PAGE_NODE_NAMES[page_name])
		page_root.mouse_filter = Control.MOUSE_FILTER_IGNORE
		page_root.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
		page_root.visible = page_name == current_page
		pages.add_child(page_root)
		page_nodes[page_name] = page_root

		var title := Label.new()
		title.name = "Title"
		title.mouse_filter = Control.MOUSE_FILTER_IGNORE
		page_root.add_child(title)

		var rows := Control.new()
		rows.name = "Rows"
		rows.mouse_filter = Control.MOUSE_FILTER_IGNORE
		rows.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
		page_root.add_child(rows)

		var arrow := Label.new()
		arrow.name = "Arrow"
		arrow.mouse_filter = Control.MOUSE_FILTER_IGNORE
		arrow.text = ">"
		rows.add_child(arrow)

		var hint := Label.new()
		hint.name = "Hint"
		hint.mouse_filter = Control.MOUSE_FILTER_IGNORE
		page_root.add_child(hint)

		row_buttons[page_name] = []
		row_data[page_name] = []

	# The exit notice line (e.g. no missions registered).
	notice_label = Label.new()
	notice_label.name = "Notice"
	notice_label.mouse_filter = Control.MOUSE_FILTER_IGNORE
	add_child(notice_label)

	# W11.5 mission result overlay.
	result_overlay = Control.new()
	result_overlay.name = "MissionResult"
	result_overlay.mouse_filter = Control.MOUSE_FILTER_STOP
	result_overlay.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	result_overlay.visible = false
	add_child(result_overlay)

	var dim := ColorRect.new()
	dim.name = "Dim"
	dim.color = RESULT_DIM_COLOR
	dim.mouse_filter = Control.MOUSE_FILTER_IGNORE
	dim.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	result_overlay.add_child(dim)

	var center := CenterContainer.new()
	center.name = "Center"
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	center.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	result_overlay.add_child(center)

	var panel := PanelContainer.new()
	panel.name = "Panel"
	panel.custom_minimum_size = Vector2(420.0, 220.0)
	center.add_child(panel)

	var lines := VBoxContainer.new()
	lines.name = "Lines"
	lines.alignment = BoxContainer.ALIGNMENT_CENTER
	panel.add_child(lines)

	result_banner = Label.new()
	result_banner.name = "Banner"
	result_banner.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(result_banner)

	result_detail = Label.new()
	result_detail.name = "Detail"
	result_detail.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(result_detail)

	var buttons := HBoxContainer.new()
	buttons.name = "Buttons"
	buttons.alignment = BoxContainer.ALIGNMENT_CENTER
	lines.add_child(buttons)

	result_retry = Button.new()
	result_retry.name = "Retry"
	result_retry.text = RESULT_RETRY_TEXT
	result_retry.pressed.connect(func() -> void: result_action("retry"))
	buttons.add_child(result_retry)

	result_next_button = Button.new()
	result_next_button.name = "NextMission"
	result_next_button.text = RESULT_NEXT_TEXT
	result_next_button.pressed.connect(func() -> void: result_action("next"))
	buttons.add_child(result_next_button)

	result_continue = Button.new()
	result_continue.name = "Continue"
	result_continue.text = RESULT_CONTINUE_TEXT
	result_continue.pressed.connect(func() -> void: result_action("continue"))
	buttons.add_child(result_continue)

	_rebuild_settings_model()
	_rebuild_all_pages()
	_apply_art()
	_layout_all()


## Applies a front-end plan report and the art resources, then rebuilds every
## page. Both Dictionaries are optional: an empty plan keeps the native fallback
## table, empty art keeps the plain composition.
func configure(new_plan: Dictionary, art: Dictionary = {}) -> void:
	ensure_built()
	plan = new_plan.duplicate(true)
	result_labels = plan.get("result", {}) if plan.get("result", {}) is Dictionary else {}
	art_textures = {}
	fonts = {}
	if not art.is_empty():
		var textures: Variant = art.get("textures", {})
		if textures is Dictionary:
			art_textures = textures
		var font_map: Variant = art.get("fonts", {})
		if font_map is Dictionary:
			fonts = font_map
	_rebuild_settings_model()
	_rebuild_all_pages()
	_apply_art()
	_layout_all()


## Shows/hides one page container (all pages stay built).
func show_page(page_name: String) -> void:
	ensure_built()
	if not PAGE_ORDER.has(page_name):
		return
	current_page = page_name
	selected = 0
	for page: String in PAGE_ORDER:
		(page_nodes[page] as Control).visible = page == page_name
	_rebuild_page(page_name)
	_layout_page(page_name)
	_update_selection(page_name)
	_grab_selected()
	page_changed.emit(page_name)


## Applies a Back event (Escape): a subpage returns to its parent, Main asks to
## leave (the reference rule). Returns the page now shown.
func go_back() -> String:
	var back_target: String = str(_page_entry(current_page).get("back_target", BACK_TARGETS.get(current_page, "")))
	if back_target.is_empty():
		quit_requested.emit()
		return current_page
	var from_page: String = current_page
	show_page(back_target)
	# Select the row that opened the page we left (reference restore rule).
	var rows: Array = row_data.get(back_target, [])
	for index: int in range(rows.size()):
		if str(rows[index].get("target", "")) == from_page:
			selected = index
			_update_selection(back_target)
			break
	return current_page


## One logical event: up/down/left/right/accept/back. Returns
## {handled, page, selected, action} so tests can drive navigation headlessly.
func handle_event(event_name: String) -> Dictionary:
	ensure_built()
	var result := {"handled": false, "page": current_page, "selected": selected, "action": "none"}
	var rows: Array = row_data.get(current_page, [])
	match event_name:
		"up":
			_move_selection(rows, -1)
			result.handled = true
		"down":
			_move_selection(rows, 1)
			result.handled = true
		"left", "right":
			var row: Dictionary = rows[selected] if selected >= 0 and selected < rows.size() else {}
			if not bool(row.get("enabled", true)):
				row = {}
			var action: String = str(row.get("action", "none"))
			if action == "adjust_setting":
				_adjust_setting(row, 1 if event_name == "right" else -1)
				result.action = "adjust_setting"
				result.handled = true
			elif action == "toggle_hud":
				_toggle_hud()
				result.action = "toggle_hud"
				result.handled = true
			elif current_page == "saveload" and ["toggle_slot_mode", "save_slot", "load_slot"].has(action):
				slot_mode = 1 if event_name == "right" else 0
				result.action = "toggle_slot_mode"
				result.handled = true
		"accept":
			result.action = activate_selected()
			result.handled = true
		"back":
			go_back()
			result.action = "back"
			result.handled = true
	_update_selection(current_page)
	_grab_selected()
	result.page = current_page
	result.selected = selected
	return result


## Moves the selection by `delta`, wrapping and skipping disabled rows.
func _move_selection(rows: Array, delta: int) -> void:
	if rows.is_empty() or delta == 0:
		return
	var count: int = rows.size()
	var candidate: int = selected
	for _attempt: int in range(count):
		candidate = (candidate + delta + count) % count
		if bool(rows[candidate].get("enabled", true)):
			selected = candidate
			return


## Activates the selected row; returns the action name.
func activate_selected() -> String:
	var rows: Array = row_data.get(current_page, [])
	if selected < 0 or selected >= rows.size():
		return "none"
	var row: Dictionary = rows[selected]
	if not bool(row.get("enabled", true)):
		return "none"
	var action: String = str(row.get("action", "none"))
	if action == "back":
		go_back()
		return "back"
	if action == "quit":
		quit_requested.emit()
		return "quit"
	if action == "play":
		play_requested.emit()
		return "play"
	if action == "continue":
		continue_requested.emit()
		return "continue"
	if action == "options":
		show_page("options")
		return "options"
	if action == "select_mission":
		show_page("missions")
		return "select_mission"
	if action == "saveload":
		show_page("saveload")
		return "saveload"
	if action == "toggle_hud":
		_toggle_hud()
		return "toggle_hud"
	if action == "toggle_slot_mode":
		slot_mode = 1 - slot_mode
		_rebuild_page(current_page)
		return "toggle_slot_mode"
	if action == "save_slot":
		slot_save_requested.emit(int(row.get("slot", 0)))
		return "save_slot"
	if action == "load_slot":
		slot_load_requested.emit(int(row.get("slot", 0)))
		return "load_slot"
	if action == "play_mission":
		var mission_id: String = str(row.get("mission_id", ""))
		if not mission_id.is_empty():
			mission_requested.emit(mission_id)
			return "play_mission"
		return "none"
	if action == "adjust_setting":
		_adjust_setting(row, 1)
		return "adjust_setting"
	if action == "reset_settings":
		_reset_page_settings(current_page)
		settings_reset.emit(current_page)
		return "reset_settings"
	var target: String = str(row.get("target", ""))
	if not target.is_empty() and PAGE_ORDER.has(target):
		show_page(target)
		return action
	return action


## Replaces the save slot rows (the bridge's list_slots() entries, caller
## order preserved) and rebuilds the SaveLoad page.
func set_slots(entries: Array) -> void:
	ensure_built()
	slots = entries.duplicate(true)
	if current_page == "saveload":
		_rebuild_page("saveload")
		_layout_page("saveload")
		_update_selection("saveload")


## Replaces the mission rows (mission ids, caller order preserved).
func set_missions(ids: Array) -> void:
	ensure_built()
	missions = ids.duplicate()
	if current_page == "missions":
		_rebuild_page("missions")
		_layout_page("missions")
		_update_selection("missions")


## Enables/disables the CONTINUE row.
func set_can_continue(value: bool) -> void:
	can_continue = value
	_rebuild_page("main")


## Mirrors the in-game HUD flag on the Options GAME HUD row (no signal: this is
## the state push, not a player action).
func set_hud_on(value: bool) -> void:
	hud_on = value
	_settings.set_value(JCFrontendSettings.HUD_MASTER_KEY, 1 if value else 0)
	if current_page == "options":
		_rebuild_page("options")


## One deterministic notice line ("" clears it).
func set_notice(text: String) -> void:
	ensure_built()
	notice_label.text = text
	notice_label.visible = not text.is_empty()
	_layout_notice()


## Shows the W11.5 mission result screen. `outcome` is "complete" or "failed",
## `mission_id` the finished mission and `next_id` the next campaign mission
## ("" disables the Next button).
func show_mission_result(outcome: String, mission_id: String, next_id: String = "") -> void:
	ensure_built()
	result_visible = true
	result_outcome = outcome
	result_mission = mission_id
	result_next = next_id
	result_overlay.visible = true
	result_banner.text = str(result_labels.get("banner_complete", RESULT_COMPLETE_TEXT)) if outcome == "complete" else str(result_labels.get("banner_failed", RESULT_FAILED_TEXT))
	var detail: String = mission_id
	if not next_id.is_empty():
		detail += "   NEXT: " + next_id
	result_detail.text = detail
	if result_next_button != null:
		result_next_button.disabled = next_id.is_empty()
	_layout_result()
	if is_inside_tree() and result_retry != null:
		result_retry.grab_focus()


## Hides the result screen.
func hide_mission_result() -> void:
	result_visible = false
	if result_overlay != null:
		result_overlay.visible = false


## The next mission row's id ("" when none).
func result_next_mission() -> String:
	return result_next


## One result button action ("retry"/"next"/"continue"), also callable by tests.
func result_action(action: String) -> void:
	match action:
		"retry":
			retry_requested.emit()
		"next":
			if not result_next.is_empty():
				next_mission_requested.emit()
		"continue":
			result_continue_requested.emit()


## Opens the menu (visible). The current page stays.
func open() -> void:
	ensure_built()
	visible = true
	_rebuild_page(current_page)
	_layout_all()
	_grab_selected()


## Hides the menu.
func close() -> void:
	visible = false


func is_shown() -> bool:
	return visible


## --- plan reading ---------------------------------------------------------


func _page_entry(page_name: String) -> Dictionary:
	var pages: Variant = plan.get("pages", [])
	if pages is Array:
		for entry: Variant in pages:
			if entry is Dictionary and str(entry.get("page", "")) == page_name:
				return entry
	return {}


func _page_items(page_name: String) -> Array:
	var entry := _page_entry(page_name)
	var items: Variant = entry.get("items", [])
	if items is Array and not (items as Array).is_empty():
		return items
	return FALLBACK_ITEMS.get(page_name, [])


## The logical rows of one page with dynamic rows expanded from runtime data.
func _runtime_rows(page_name: String) -> Array:
	var rows: Array = []
	for item: Variant in _page_items(page_name):
		if not (item is Dictionary):
			continue
		var row: Dictionary = (item as Dictionary).duplicate(true)
		if bool(row.get("dynamic", false)):
			if page_name == "missions":
				if missions.is_empty():
					rows.append({"id": "missions.empty", "label": "NO MISSIONS REGISTERED", "action": "none", "enabled": false})
				else:
					for mission_id: Variant in missions:
						rows.append({"id": "missions." + str(mission_id), "label": str(mission_id), "action": "play_mission", "mission_id": str(mission_id), "enabled": true, "dynamic": true})
			elif page_name == "saveload":
				if slots.is_empty():
					rows.append({"id": "saveload.empty", "label": "NO SAVES", "action": "none", "enabled": false})
				else:
					for entry: Variant in slots:
						if not (entry is Dictionary):
							continue
						var slot: int = int((entry as Dictionary).get("slot", 0))
						var label: String = str((entry as Dictionary).get("label", ""))
						var mission: String = str((entry as Dictionary).get("mission", ""))
						var objective: String = str((entry as Dictionary).get("objective", ""))
						var occupied: bool = not mission.is_empty() or not label.is_empty()
						var row_label: String = "SLOT %d" % slot
						if not mission.is_empty():
							row_label += "  " + mission
						if not objective.is_empty():
							row_label += "  " + objective
						if not label.is_empty():
							row_label += "  " + label
						var load_mode: bool = slot_mode == 1
						rows.append({"id": "saveload.slot%d" % slot, "label": row_label, "action": "load_slot" if load_mode else "save_slot", "slot": slot, "enabled": occupied if load_mode else true, "dynamic": true})
			continue
		if page_name == "options" and str(row.get("action", "")) == "toggle_hud":
			row["label"] = str(row.get("label", "GAME HUD")) + ": " + ("ON" if hud_on else "OFF")
		if page_name == "saveload" and str(row.get("action", "")) == "toggle_slot_mode":
			row["label"] = "MODE: " + ("LOAD" if slot_mode == 1 else "SAVE")
		if page_name == "main" and str(row.get("action", "")) == "continue":
			row["enabled"] = can_continue
		if str(row.get("action", "")) == "adjust_setting":
			row["value"] = _setting_value_text(row)
		rows.append(row)
	return rows


## --- node building ---------------------------------------------------------


func _rebuild_all_pages() -> void:
	for page_name: String in PAGE_ORDER:
		_rebuild_page(page_name)


func _rebuild_page(page_name: String) -> void:
	if not built or not page_nodes.has(page_name):
		return
	var page_root: Control = page_nodes[page_name]
	var rows_holder: Control = page_root.get_node_or_null("Rows")
	if rows_holder == null:
		return
	for child: Node in rows_holder.get_children():
		if child.name != "Arrow":
			child.free()
	var rows: Array = _runtime_rows(page_name)
	var buttons: Array = []
	row_data[page_name] = rows
	for index: int in range(rows.size()):
		var row: Dictionary = rows[index]
		var button := Button.new()
		button.name = "Row%d" % index
		button.flat = true
		button.alignment = HORIZONTAL_ALIGNMENT_LEFT
		button.text = str(row.get("label", ""))
		button.focus_mode = Control.FOCUS_ALL if bool(row.get("enabled", true)) else Control.FOCUS_NONE
		button.disabled = not bool(row.get("enabled", true))
		button.mouse_filter = Control.MOUSE_FILTER_STOP
		button.pressed.connect(_on_row_pressed.bind(page_name, index))
		button.focus_entered.connect(_on_row_focused.bind(page_name, index))
		rows_holder.add_child(button)
		buttons.append(button)
		# The authored value column (radio/spinner) as a separate label.
		if not str(row.get("value", "")).is_empty() and float(row.get("value_x", 0.0)) > 0.0:
			var value := Label.new()
			value.name = "Value%d" % index
			value.text = str(row.get("value", ""))
			value.mouse_filter = Control.MOUSE_FILTER_IGNORE
			rows_holder.add_child(value)
	row_buttons[page_name] = buttons
	var arrow: Label = rows_holder.get_node_or_null("Arrow")
	if arrow != null:
		arrow.visible = not buttons.is_empty()
	_update_selection(page_name)


func _on_row_pressed(page_name: String, index: int) -> void:
	if page_name != current_page:
		show_page(page_name)
	selected = index
	activate_selected()


func _on_row_focused(page_name: String, index: int) -> void:
	if page_name != current_page:
		return
	selected = index
	_update_selection(page_name)


func _grab_selected() -> void:
	if not is_inside_tree():
		return
	var buttons: Array = row_buttons.get(current_page, [])
	if selected >= 0 and selected < buttons.size():
		var button: Button = buttons[selected]
		if button != null and not button.disabled:
			button.grab_focus()


func _update_selection(page_name: String) -> void:
	var buttons: Array = row_buttons.get(page_name, [])
	var rows: Array = row_data.get(page_name, [])
	if buttons.is_empty():
		return
	selected = clampi(selected, 0, buttons.size() - 1)
	var entry := _page_entry(page_name)
	var selected_color: Color = _color_from(entry.get("selected_color", null), NATIVE_SELECTED_COLOR)
	var unselected_color: Color = _color_from(entry.get("unselected_color", null), NATIVE_UNSELECTED_COLOR)
	for index: int in range(buttons.size()):
		var button: Button = buttons[index]
		if button == null:
			continue
		var color: Color = selected_color if index == selected else unselected_color
		button.add_theme_color_override("font_color", color)
		button.add_theme_color_override("font_hover_color", selected_color)
		button.add_theme_color_override("font_focus_color", selected_color)
		button.add_theme_color_override("font_pressed_color", selected_color)
	var arrow: Label = (page_nodes[page_name] as Control).get_node_or_null("Rows/Arrow")
	if arrow != null:
		var row_rect: Rect2 = buttons[selected].get_rect()
		arrow.position = Vector2(row_rect.position.x, row_rect.position.y)
		arrow.size = Vector2(_indent(page_name), row_rect.size.y)
		arrow.add_theme_color_override("font_color", selected_color)


func _color_from(value: Variant, fallback: Color) -> Color:
	if value is Dictionary:
		return Color(float(value.get("r", fallback.r)), float(value.get("g", fallback.g)), float(value.get("b", fallback.b)), float(value.get("a", fallback.a)))
	return fallback


## --- layout ---------------------------------------------------------------


func _viewport_size() -> Vector2:
	var extent: Vector2 = size
	if extent.x <= 0.0 or extent.y <= 0.0:
		extent = DESIGN_SIZE
	return extent


## The centred 16:9 content rect (mirrors jc_frontend_viewport_rect).
func _content_rect() -> Rect2:
	var extent := _viewport_size()
	var content := Rect2(Vector2.ZERO, extent)
	if extent.x * 9.0 <= extent.y * 16.0:
		content.size.y = extent.x * 9.0 / 16.0
	else:
		content.size.x = extent.y * 16.0 / 9.0
	content.position = (extent - content.size) * 0.5
	return content


func _anchor_point(x: float, y: float) -> Vector2:
	var content := _content_rect()
	return content.position + Vector2(x, y) * content.size


func _indent(page_name: String) -> float:
	var entry := _page_entry(page_name)
	var content := _content_rect()
	return maxf(4.0, float(entry.get("step_x", 0.032)) * content.size.x)


func _row_height(page_name: String) -> float:
	var entry := _page_entry(page_name)
	var content := _content_rect()
	var step: float = float(entry.get("step_y", 0.047))
	return maxf(16.0, step * content.size.y)


func _font_size(page_name: String, small: bool = false) -> int:
	var entry := _page_entry(page_name)
	var content := _content_rect()
	var scale: float = float(entry.get("scale_y", 0.7))
	if small:
		scale *= 0.8
	return clampi(int(round(20.0 * scale * content.size.y / 720.0)), 8, 64)


func _layout_all() -> void:
	if not built:
		return
	for page_name: String in PAGE_ORDER:
		_layout_page(page_name)
	_layout_notice()
	_layout_result()


func _layout_page(page_name: String) -> void:
	var page_root: Control = page_nodes.get(page_name, null)
	if page_root == null:
		return
	var entry := _page_entry(page_name)
	var content := _content_rect()
	var title: Label = page_root.get_node_or_null("Title")
	if title != null:
		title.text = str(entry.get("title", FALLBACK_TITLES.get(page_name, page_name.to_upper())))
		title.position = _anchor_point(float(entry.get("title_x", 0.124)), float(entry.get("title_y", 0.06)))
		title.size = Vector2(content.size.x * 0.8, _row_height(page_name) * 1.4)
		title.add_theme_font_size_override("font_size", _font_size(page_name))
		title.add_theme_color_override("font_color", NATIVE_SELECTED_COLOR)
		_apply_font(title, str(entry.get("title_font", entry.get("font", ""))))
	var hint: Label = page_root.get_node_or_null("Hint")
	if hint != null:
		hint.text = str(entry.get("hint", ""))
		hint.position = _anchor_point(float(entry.get("hint_x", 0.124)), float(entry.get("hint_y", 0.63)))
		hint.size = Vector2(content.size.x * 0.8, _row_height(page_name))
		hint.add_theme_font_size_override("font_size", _font_size(page_name, true))
		hint.add_theme_color_override("font_color", NATIVE_UNSELECTED_COLOR)
		_apply_font(hint, str(entry.get("hint_font", "")))
	var rows_holder: Control = page_root.get_node_or_null("Rows")
	if rows_holder == null:
		return
	var origin := _anchor_point(float(entry.get("x", 0.073)), float(entry.get("y", 0.414)))
	var row_height := _row_height(page_name)
	var indent := _indent(page_name)
	var buttons: Array = row_buttons.get(page_name, [])
	for index: int in range(buttons.size()):
		var button: Button = buttons[index]
		if button == null:
			continue
		var row: Dictionary = row_data[page_name][index]
		var row_y: float = origin.y + row_height * float(index)
		button.position = Vector2(origin.x, row_y)
		button.size = Vector2(maxf(64.0, content.size.x * 0.82 - indent), row_height)
		button.add_theme_font_size_override("font_size", _font_size(page_name))
		_apply_font(button, str(entry.get("font", "")))
		var style := StyleBoxEmpty.new()
		style.content_margin_left = indent + 4.0
		for state_name: String in ["normal", "hover", "pressed", "focus", "disabled"]:
			button.add_theme_stylebox_override(state_name, style)
		if not str(row.get("value", "")).is_empty():
			var value: Label = rows_holder.get_node_or_null("Value%d" % index)
			if value != null:
				value.position = Vector2(_anchor_point(float(row.get("value_x", 0.368)), 0.0).x, row_y)
				var value_width := float(row.get("value_width", 0.0))
				if value_width <= 0.0:
					value_width = 0.3
				value.size = Vector2(content.size.x * value_width, row_height)
				value.add_theme_font_size_override("font_size", _font_size(page_name))
				value.add_theme_color_override("font_color", NATIVE_SELECTED_COLOR)
				_apply_font(value, str(entry.get("font", "")))
	_update_selection(page_name)


func _layout_notice() -> void:
	if notice_label == null:
		return
	var content := _content_rect()
	notice_label.position = _anchor_point(0.124, 0.68)
	notice_label.size = Vector2(content.size.x * 0.7, 24.0)
	notice_label.add_theme_color_override("font_color", Color(0.93, 0.59, 0.43, 1.0))


func _layout_result() -> void:
	if result_overlay == null:
		return
	var banner_font: Font = fonts.get("font_pda", null)
	if result_banner != null:
		result_banner.add_theme_font_size_override("font_size", 28)
		result_banner.add_theme_color_override("font_color", NATIVE_SELECTED_COLOR)
		if banner_font != null:
			result_banner.add_theme_font_override("font", banner_font)
	if result_detail != null:
		result_detail.add_theme_font_size_override("font_size", 16)
		result_detail.add_theme_color_override("font_color", NATIVE_UNSELECTED_COLOR)


func _apply_art() -> void:
	if not built:
		return
	var background: TextureRect = get_node_or_null("Background")
	if background == null:
		return
	var texture: Texture2D = art_textures.get("frontend_intro.dds", null)
	background.texture = texture


## Authored font reference -> loaded FontFile, when the art is available.
func _apply_font(control: Control, reference: String) -> void:
	if control == null or reference.is_empty():
		return
	var key: String = ""
	if reference.find("font_pda_small") != -1:
		key = "font_pda_small"
	elif reference.find("font_pda") != -1:
		key = "font_pda"
	if key.is_empty():
		return
	var font: Font = fonts.get(key, null)
	if font != null:
		control.add_theme_font_override("font", font)


## --- settings (W14.27: model, persistence in game_root) ---------------------


## The settings model (page -> item -> type/range/default/provenance).
func settings_model() -> JCFrontendSettings:
	return _settings


## Saves the model to user://settings.cfg (or `path`). game_root owns the call.
func save_settings(path: String = "") -> bool:
	return _settings.save(path)


## Loads the model from user://settings.cfg (or `path`), mirrors the values into
## the legacy dictionaries and refreshes every page. Missing file: defaults.
func load_settings(path: String = "") -> bool:
	var loaded := _settings.load(path)
	_sync_setting_mirrors()
	hud_on = int(_settings.value_of(JCFrontendSettings.HUD_MASTER_KEY)) >= 1
	for page_name: String in PAGE_ORDER:
		_rebuild_page(page_name)
		_layout_page(page_name)
	return loaded


func _rebuild_settings_model() -> void:
	var rows_by_page: Dictionary = {}
	for page_name: String in PAGE_ORDER:
		rows_by_page[page_name] = _page_items(page_name)
	_settings.build(rows_by_page)
	_sync_setting_mirrors()


## Keeps the W11.2 dictionaries readable for callers that used them directly.
func _sync_setting_mirrors() -> void:
	setting_indices.clear()
	setting_fractions.clear()
	for key: String in _settings.items:
		var item: Dictionary = _settings.items[key]
		var setting_id := int(item.get("setting_id", -1))
		if setting_id < 0:
			continue
		if str(item.get("type", "")) == "range":
			setting_fractions[setting_id] = float(_settings.value_of(key))
		else:
			setting_indices[setting_id] = int(_settings.value_of(key))


## Flips the HUD master switch, updates the model and announces the change.
func _toggle_hud() -> void:
	hud_on = not hud_on
	_settings.set_value(JCFrontendSettings.HUD_MASTER_KEY, 1 if hud_on else 0)
	_rebuild_page(current_page)
	_layout_page(current_page)
	hud_toggled.emit(hud_on)


func _setting_value_text(row: Dictionary) -> String:
	var item := _settings.item_for_setting(int(row.get("setting_id", -1)))
	if item.is_empty():
		return ""
	return _settings.value_text(str(item.get("key", "")))


func _adjust_setting(row: Dictionary, delta: int) -> void:
	var setting_id := int(row.get("setting_id", -1))
	var item := _settings.item_for_setting(setting_id)
	if item.is_empty():
		return
	_settings.adjust(str(item.get("key", "")), delta)
	_sync_setting_mirrors()
	setting_adjusted.emit(setting_id, delta)
	_rebuild_page(current_page)
	_layout_page(current_page)


func _reset_page_settings(page_name: String) -> void:
	_settings.reset_page(page_name)
	_sync_setting_mirrors()
	hud_on = int(_settings.value_of(JCFrontendSettings.HUD_MASTER_KEY)) >= 1
	_rebuild_page(page_name)
	_layout_page(page_name)


## --- input ---------------------------------------------------------------


func _unhandled_input(event: InputEvent) -> void:
	if not visible:
		return
	if result_visible:
		if event.is_action_pressed("ui_cancel"):
			result_action("continue")
			get_viewport().set_input_as_handled()
		return
	if event.is_action_pressed("ui_up"):
		handle_event("up")
		get_viewport().set_input_as_handled()
	elif event.is_action_pressed("ui_down"):
		handle_event("down")
		get_viewport().set_input_as_handled()
	elif event.is_action_pressed("ui_left"):
		handle_event("left")
		get_viewport().set_input_as_handled()
	elif event.is_action_pressed("ui_right"):
		handle_event("right")
		get_viewport().set_input_as_handled()
	elif event.is_action_pressed("ui_accept"):
		handle_event("accept")
		get_viewport().set_input_as_handled()
	elif event.is_action_pressed("ui_cancel"):
		handle_event("back")
		get_viewport().set_input_as_handled()
