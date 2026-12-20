extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")
const JCSaveLoadMenu = preload("res://scripts/save_load_menu.gd")
const JCPauseMenu = preload("res://scripts/pause_menu.gd")

## Tests for W11.6 save/load UI (save_load_menu.gd, pause_menu.gd and the
## game_root.gd pause-gate integration):
## - the modal nodes and the deterministic slot row text,
## - save/load/delete signal routing and the first-free-slot rule,
## - the pause gate's save_load_modal sub-state (input gated, native bit
##   mirrored, close keeps the pause menu's gate),
## - the autosave-on-checkpoint driver.
##
## Pure GDScript: a slot spy stands in for JCGameBridge, so no native extension
## and no installation are needed. Every file path stays under OS temp.


## Stands in for JCGameBridge's slot surface; records every call.
class SlotSpy extends RefCounted:
	var saved: Array = []
	var loaded: Array = []
	var deleted: Array = []
	var substates: Array = []
	var listing: Array = []
	var list_calls: int = 0

	func list_slots() -> Dictionary:
		list_calls += 1
		return {"disposition": "ok", "slots": listing, "invalid_slots": [], "error": {}}

	func save_slot(slot: int, label: String = "") -> Dictionary:
		saved.append([slot, label])
		return {"disposition": "ok", "slot": slot, "metadata": {"slot": slot}, "error": {}}

	func load_slot(slot: int) -> Dictionary:
		loaded.append(slot)
		return {"disposition": "ok", "slot": slot, "metadata": {}, "records": 1, "error": {}}

	func delete_slot(slot: int) -> Dictionary:
		deleted.append(slot)
		return {"disposition": "ok", "slot": slot, "removed": true, "error": {}}

	func set_substates(mask: int) -> Dictionary:
		substates.append(mask)
		return {"disposition": "ok", "substates": mask, "error": {}}

	func snapshot() -> Dictionary:
		return {}


func _menu() -> Node:
	var menu := JCSaveLoadMenu.new()
	menu.ensure_built()
	return menu


func test_modal_nodes_and_slot_rows() -> void:
	var menu := _menu()
	expect_true(menu.panel != null, "the panel exists")
	expect_true(menu.slot_list != null, "the slot list exists")
	expect_true(menu.save_button != null, "the Save button exists")
	expect_true(menu.load_button != null, "the Load button exists")
	expect_true(menu.delete_button != null, "the Delete button exists")
	expect_true(menu.close_button != null, "the Close button exists")
	expect_true(menu.empty_label != null, "the empty label exists")
	expect_false(menu.visible, "the modal starts hidden")
	menu.set_slots([
		{"slot": 3, "mission": "A1M1", "objective": "OBJ_1", "label": "Checkpoint", "tick": 120},
	])
	expect_eq(menu.slot_list.item_count, 1, "one row per slot")
	expect_true(menu.slot_list.get_item_text(0).contains("SLOT 3"), "the row names the slot")
	expect_true(menu.slot_list.get_item_text(0).contains("A1M1"), "the row names the mission")
	expect_true(menu.slot_list.get_item_text(0).contains("OBJ_1"), "the row names the objective")
	expect_true(menu.slot_list.get_item_text(0).contains("T120"), "the row shows the deterministic tick")
	expect_eq(menu.selected, 3, "the first row is selected")
	menu.set_slots([])
	expect_true(menu.empty_label.visible, "the empty label shows without slots")
	menu.free()


func test_first_free_slot_and_action_signals() -> void:
	var menu := _menu()
	var events: Array = []
	menu.save_requested.connect(func(slot: int) -> void: events.append(["save", slot]))
	menu.load_requested.connect(func(slot: int) -> void: events.append(["load", slot]))
	menu.delete_requested.connect(func(slot: int) -> void: events.append(["delete", slot]))
	var closed: Array = [0]
	menu.closed.connect(func() -> void: closed[0] += 1)

	menu.set_slots([])
	expect_eq(menu.first_free_slot(), 0, "the first free slot starts at 0")
	menu.save_button.pressed.emit()
	expect_eq(events, [["save", 0]], "Save targets the first free slot without a selection")

	menu.set_slots([{"slot": 0}, {"slot": 2}])
	expect_eq(menu.first_free_slot(), 1, "the first gap is chosen")
	events.clear()
	menu.save_button.pressed.emit()
	expect_eq(events, [["save", 0]], "Save overwrites the selected slot")
	menu.load_button.pressed.emit()
	menu.delete_button.pressed.emit()
	expect_eq(events, [["save", 0], ["load", 0], ["delete", 0]], "Load/Delete target the selection")

	menu.slot_list.select(1)
	menu.slot_list.item_selected.emit(1)
	events.clear()
	menu.load_button.pressed.emit()
	expect_eq(events, [["load", 2]], "selecting row 1 targets slot 2")

	menu.close_button.pressed.emit()
	expect_eq(closed[0], 1, "Close emits the closed signal")
	expect_false(menu.visible, "Close hides the modal")
	menu.free()


func test_pause_menu_exposes_the_save_load_action() -> void:
	var menu := JCPauseMenu.new()
	menu.ensure_built()
	expect_true(menu.save_load_button != null, "the pause menu has the Save/Load button")
	var reported: Array = [0]
	menu.save_load_requested.connect(func() -> void: reported[0] += 1)
	if menu.save_load_button != null:
		menu.save_load_button.pressed.emit()
	expect_eq(reported[0], 1, "the button emits the request")
	menu.free()


func test_modal_engages_the_pause_gate_and_mirrors_the_substate() -> void:
	var root := JCGameRoot.new()
	root.hud_layer = CanvasLayer.new()
	var spy := SlotSpy.new()
	spy.listing = [{"slot": 1, "mission": "A1M1", "objective": "OBJ_1", "label": "L", "tick": 5}]
	root.game_bridge = spy

	root.open_save_load_menu()
	expect_true(root.paused, "opening the modal engages the pause gate")
	expect_true(root.save_load_modal_open, "the modal flag is set")
	expect_true(root.save_load_menu != null, "the modal menu exists")
	if root.save_load_menu != null:
		expect_true(root.save_load_menu.visible, "the modal is shown")
		expect_eq(root.save_load_menu.slot_list.item_count, 1, "the listing filled the rows")
	expect_eq(spy.substates, [JCGameRoot.SESSION_SUBSTATE_SAVE_LOAD],
			"the native save_load_modal sub-state is mirrored")

	# Input is gated while the modal is open, even if the pause flag were off.
	root.paused = false
	var gated: Dictionary = root.apply_pause_input(
		{"move_x": 1.0, "move_z": -1.0, "look_pitch": 0.5, "look_yaw": -0.5, "actions": 1 | 8})
	expect_eq(gated.get("move_x", 9.0), 0.0, "move_x is gated by the modal")
	expect_eq(gated.get("move_z", 9.0), 0.0, "move_z is gated by the modal")
	expect_eq(int(gated.get("actions", -1)), 0, "actions are gated by the modal")
	root.paused = true
	# The pause edge is swallowed while the modal is open (the modal owns the
	# gate; one bit would otherwise unpause the native session).
	var pause_edge: Dictionary = root.apply_pause_input({"actions": JCGameRoot.PAUSE_ACTION_BIT})
	expect_true(root.paused, "the pause edge does not unpause under the modal")
	expect_eq(int(pause_edge.get("actions", -1)), 0,
			"the pause control bit is not forwarded under the modal")
	root._pause_held_last = false

	# Save/load/delete routing through the root.
	root._on_save_slot_requested(5)
	expect_eq(spy.saved, [[5, ""]], "save forwards the slot")
	root._on_load_slot_requested(5)
	expect_eq(spy.loaded, [5], "load forwards the slot")
	root._on_delete_slot_requested(5)
	expect_eq(spy.deleted, [5], "delete forwards the slot")

	# Closing clears the sub-state mirror but keeps the pause gate (the pause
	# menu is still open behind it).
	root.close_save_load_menu()
	expect_false(root.save_load_modal_open, "the modal flag clears")
	expect_true(root.paused, "the pause gate stays engaged")
	expect_eq(spy.substates, [JCGameRoot.SESSION_SUBSTATE_SAVE_LOAD, 0],
			"the native bit is cleared on close")
	if root.save_load_menu != null:
		expect_false(root.save_load_menu.visible, "the modal hides")

	root.resume_game()
	expect_false(root.paused, "resume leaves the pause gate")
	root.shutdown()
	if root.hud_layer != null:
		root.hud_layer.free()
	root.free()


func test_autosave_on_new_checkpoint() -> void:
	var root := JCGameRoot.new()
	var spy := SlotSpy.new()
	root.game_bridge = spy
	root.last_snapshot = {"checkpoints_served": 2}
	expect_true(root.maybe_autosave_checkpoint(), "a new checkpoint autosaves")
	expect_eq(spy.saved, [[JCGameRoot.AUTOSAVE_SLOT, "AUTOSAVE"]], "the autosave slot is written")
	expect_false(root.maybe_autosave_checkpoint(), "the same checkpoint is not saved twice")
	root.last_snapshot = {"checkpoints_served": 3}
	expect_true(root.maybe_autosave_checkpoint(), "the next checkpoint autosaves again")
	expect_eq(spy.saved.size(), 2, "one write per checkpoint")
	root.free()
