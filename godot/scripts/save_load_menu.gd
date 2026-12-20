extends Control

## W11.6 modal save/load menu (playability plan W11.6 "modal save/load UI";
## W0.6 save_load_modal sub-state).
##
## Contract:
##   Inputs: set_slots(entries) with the bridge's list_slots() Array (each
##   entry {slot, mission, label, objective, tick, ...}); open()/close() from
##   the game root's pause gate.
##   Outputs: a full-rect Control with a dimmed backdrop and a centred panel:
##   the slot list (mission/objective summary per slot), Save / Load / Delete
##   / Close buttons and one signal per action (save_requested,
##   load_requested, delete_requested, closed), each carrying the slot index.
##   The menu never touches the session or the filesystem itself: the root
##   forwards the signals to JCGameBridge.
##   Errors: none by design; every node is created in ensure_built().
##   Provenance: NATIVE minimal composition. docs/decoding-reference.md has no
##   in-game save/load layout (the W11.2 front-end pages are the original
##   authored menus and are a separate surface), so text, colours and panel
##   geometry are labelled native.
##   Headless-safe: plain Control/ColorRect/PanelContainer/Label/ItemList/
##   Button nodes, no DisplayServer calls; grab_focus is guarded to the tree.
##   Deterministic: slot rows render in the order the caller supplies (the
##   bridge lists ascending), no wall clock is read or shown.

## Emitted by Close.
signal closed
## Emitted when Save is pressed for `slot` (an existing row or the first free).
signal save_requested(slot: int)
## Emitted when Load is pressed for `slot`.
signal load_requested(slot: int)
## Emitted when Delete is pressed for `slot`.
signal delete_requested(slot: int)

const TITLE_TEXT: String = "SAVE / LOAD"
const EMPTY_TEXT: String = "NO SAVES"
const SAVE_TEXT: String = "SAVE"
const LOAD_TEXT: String = "LOAD"
const DELETE_TEXT: String = "DELETE"
const CLOSE_TEXT: String = "CLOSE"
const BACKDROP_COLOR := Color(0.0, 0.0, 0.0, 0.7)
const PANEL_MIN_SIZE := Vector2(460.0, 320.0)
const LIST_MIN_SIZE := Vector2(420.0, 180.0)

var panel: PanelContainer = null
var slot_list: ItemList = null
var empty_label: Label = null
var save_button: Button = null
var load_button: Button = null
var delete_button: Button = null
var close_button: Button = null
var built: bool = false

## Slot rows from the last set_slots call (the caller's order).
var slots: Array = []
## The selected slot index (-1 when nothing is selected).
var selected: int = -1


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
	panel.add_child(lines)

	var title := Label.new()
	title.name = "Title"
	title.text = TITLE_TEXT
	title.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(title)

	slot_list = ItemList.new()
	slot_list.name = "Slots"
	slot_list.custom_minimum_size = LIST_MIN_SIZE
	slot_list.item_selected.connect(_on_slot_selected)
	lines.add_child(slot_list)

	empty_label = Label.new()
	empty_label.name = "Empty"
	empty_label.text = EMPTY_TEXT
	empty_label.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	lines.add_child(empty_label)

	var buttons := HBoxContainer.new()
	buttons.name = "Buttons"
	buttons.alignment = BoxContainer.ALIGNMENT_CENTER
	lines.add_child(buttons)

	save_button = Button.new()
	save_button.name = "Save"
	save_button.text = SAVE_TEXT
	save_button.pressed.connect(_on_save_pressed)
	buttons.add_child(save_button)

	load_button = Button.new()
	load_button.name = "Load"
	load_button.text = LOAD_TEXT
	load_button.pressed.connect(_on_load_pressed)
	buttons.add_child(load_button)

	delete_button = Button.new()
	delete_button.name = "Delete"
	delete_button.text = DELETE_TEXT
	delete_button.pressed.connect(_on_delete_pressed)
	buttons.add_child(delete_button)

	close_button = Button.new()
	close_button.name = "Close"
	close_button.text = CLOSE_TEXT
	close_button.pressed.connect(_on_close_pressed)
	buttons.add_child(close_button)

	visible = false


## Shows the menu with the given slot rows (Array of Dictionaries from the
## bridge). Keeps any selected slot that still exists; otherwise selects the
## first row (or -1).
func open(entries: Array = []) -> void:
	ensure_built()
	set_slots(entries)
	visible = true
	if is_inside_tree() and slot_list != null and slot_list.item_count > 0:
		slot_list.grab_focus()


## Hides the menu.
func close() -> void:
	ensure_built()
	visible = false


func is_shown() -> bool:
	return visible


## Replaces the slot rows and rebuilds the list (the caller's order, no sort).
func set_slots(entries: Array) -> void:
	ensure_built()
	slots = entries.duplicate(true)
	var keep: int = selected
	slot_list.clear()
	selected = -1
	for index: int in range(slots.size()):
		var entry: Dictionary = slots[index]
		var slot: int = int(entry.get("slot", index))
		slot_list.add_item(_entry_text(entry))
		slot_list.set_item_metadata(index, slot)
		if slot == keep:
			slot_list.select(index)
			selected = slot
	if selected < 0 and slots.size() > 0:
		slot_list.select(0)
		selected = int(slots[0].get("slot", 0))
	empty_label.visible = slots.is_empty()
	_update_buttons()


## One deterministic row label: slot, mission, objective, label, tick.
func _entry_text(entry: Dictionary) -> String:
	var slot: int = int(entry.get("slot", 0))
	var mission: String = str(entry.get("mission", ""))
	var objective: String = str(entry.get("objective", ""))
	var label: String = str(entry.get("label", ""))
	var tick: int = int(entry.get("tick", 0))
	var parts: PackedStringArray = PackedStringArray()
	parts.append("SLOT %d" % slot)
	if not label.is_empty():
		parts.append(label)
	if not mission.is_empty():
		parts.append(mission)
	if not objective.is_empty():
		parts.append(objective)
	parts.append("T%d" % tick)
	return "  ".join(parts)


## The smallest slot index not present in the current rows (the Save target
## when nothing is selected).
func first_free_slot() -> int:
	var used: Dictionary = {}
	for entry: Dictionary in slots:
		used[int(entry.get("slot", -1))] = true
	var index: int = 0
	while used.has(index):
		index += 1
	return index


## The slot the action buttons target: the selection, else the first free.
func target_slot() -> int:
	return selected if selected >= 0 else first_free_slot()


func _update_buttons() -> void:
	var has_selection: bool = selected >= 0
	if load_button != null:
		load_button.disabled = not has_selection
	if delete_button != null:
		delete_button.disabled = not has_selection


func _on_slot_selected(index: int) -> void:
	selected = int(slot_list.get_item_metadata(index))
	_update_buttons()


func _on_save_pressed() -> void:
	save_requested.emit(target_slot())


func _on_load_pressed() -> void:
	if selected >= 0:
		load_requested.emit(selected)


func _on_delete_pressed() -> void:
	if selected >= 0:
		delete_requested.emit(selected)


func _on_close_pressed() -> void:
	close()
	closed.emit()
