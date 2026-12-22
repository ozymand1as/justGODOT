extends "res://tests/test_case.gd"

## Tests for the W11.2 front-end menu layer and the W11.5 mission result
## screens (godot/scripts/frontend_menu.gd).
##
## Covers: the page node structure for all nine pages (Main/Options/SaveLoad/
## Missions/General/Hud/Video/Audio/Controls), the plan-driven titles/rows,
## the navigation action graph (select/back/open), SaveLoad rows from slot
## data, the mission complete/fail screen nodes and the next-mission flow, and
## headless safety without the native extension or original content.
##
## The suite is pure GDScript: it needs no extension and no original game
## files, so it runs on a bare checkout.

const JCFrontendMenu = preload("res://scripts/frontend_menu.gd")
const JCFrontendSettings = preload("res://scripts/frontend_settings.gd")


func _make_menu() -> Control:
	var menu := JCFrontendMenu.new()
	menu.ensure_built()
	return menu


## A minimal plan report shape (the bridge's page dictionaries).
func _sample_plan() -> Dictionary:
	return {
		"pages": [
			{
				"page": "main",
				"title": "MAIN MENU",
				"title_x": 0.124,
				"title_y": 0.370,
				"hint": "{GUI_OK} Select",
				"hint_x": 0.124,
				"hint_y": 0.575,
				"x": 0.073,
				"y": 0.414,
				"step_x": 0.032,
				"step_y": 0.047,
				"scale_x": 0.7,
				"scale_y": 0.7,
				"font": "gui\\font\\font_pda.dds",
				"back_target": "main",
				"items": [
					{"id": "main.play", "label": "Start game", "action": "play"},
					{"id": "main.options", "label": "Settings", "action": "options", "target": "options"},
					{"id": "main.quit", "label": "Exit to Windows", "action": "quit"},
				],
			},
			{
				"page": "options",
				"title": "SETTINGS",
				"x": 0.073,
				"y": 0.414,
				"step_x": 0.032,
				"step_y": 0.047,
				"back_target": "main",
				"items": [
					{"id": "options.general", "label": "General", "action": "open_general", "target": "general"},
					{"id": "options.back", "label": "BACK", "action": "back"},
				],
			},
			{
				"page": "video",
				"title": "VIDEO SETTINGS",
				"x": 0.073,
				"y": 0.059,
				"step_x": 0.032,
				"step_y": 0.047,
				"back_target": "options",
				"items": [
					{"id": "video.row0", "label": "Post Effects", "action": "adjust_setting",
						"setting_id": 20, "value_x": 0.368,
						"options": ["Off", "On"]},
					{"id": "video.back", "label": "BACK", "action": "back"},
				],
			},
		],
	}


## --- page structure -------------------------------------------------------------


func test_every_page_builds_without_content() -> void:
	var menu := _make_menu()
	for page: String in JCFrontendMenu.PAGE_ORDER:
		expect_true(menu.page_nodes.has(page), "page node registered: " + page)
		var root: Control = menu.page_nodes.get(page, null)
		expect_true(root != null, "page root exists: " + page)
		if root == null:
			continue
		expect_true(root.get_node_or_null("Title") is Label, page + " has a Title label")
		expect_true(root.get_node_or_null("Rows") is Control, page + " has a Rows container")
		expect_true(root.get_node_or_null("Hint") is Label, page + " has a Hint label")
	expect_true(menu.get_node_or_null("MissionResult") is Control, "result overlay exists")
	expect_false(menu.get_node("MissionResult").visible, "result overlay starts hidden")
	expect_true(menu.get_node_or_null("Pages/PageMain") != null, "PageMain is named")
	expect_true(menu.get_node_or_null("Pages/PageSaveLoad") != null, "PageSaveLoad is named")
	menu.free()


func test_plan_titles_and_rows_apply() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	var main: Control = menu.page_nodes["main"]
	expect_eq((main.get_node("Title") as Label).text, "MAIN MENU", "main title from the plan")
	expect_eq((main.get_node("Hint") as Label).text, "{GUI_OK} Select", "hint from the plan")
	expect_eq(menu.row_buttons["main"].size(), 3, "three Main rows")
	expect_eq((menu.row_buttons["main"][0] as Button).text, "Start game", "row 0 label")
	expect_eq((menu.row_buttons["main"][1] as Button).text, "Settings", "row 1 label")
	# Video setting row carries its authored option value.
	menu.show_page("video")
	expect_eq(menu.row_buttons["video"].size(), 2, "video rows: one setting + BACK")
	expect_eq((menu.row_buttons["video"][0] as Button).text, "Post Effects", "setting label")
	var value: Label = menu.page_nodes["video"].get_node("Rows/Value0")
	expect_true(value != null, "value column label exists")
	if value != null:
		expect_eq(value.text, "Off", "value starts at the first authored option")
	menu.free()


## --- navigation -----------------------------------------------------------------


func test_navigation_action_graph() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	expect_eq(menu.current_page, "main", "starts on Main")
	menu.handle_event("down")
	expect_eq(menu.selected, 1, "down moves the selection")
	menu.handle_event("up")
	expect_eq(menu.selected, 0, "up moves it back")
	menu.handle_event("up")
	expect_eq(menu.selected, 2, "up wraps to the last row")
	var result: Dictionary = menu.handle_event("accept")
	expect_eq(str(result.get("action", "")), "quit", "Exit row is the quit action")
	# Open Options from Main.
	menu.show_page("main")
	menu.selected = 1
	result = menu.handle_event("accept")
	expect_eq(str(result.get("action", "")), "options", "Settings opens Options")
	expect_eq(menu.current_page, "options", "page switched to Options")
	# Back returns to Main and selects the row that opened Options.
	result = menu.handle_event("back")
	expect_eq(str(result.get("action", "")), "back", "back action")
	expect_eq(menu.current_page, "main", "back returns to Main")
	expect_eq(menu.selected, 1, "the opening row is selected again")
	menu.free()


func test_back_on_main_requests_quit() -> void:
	var menu := _make_menu()
	var quits: Array = [0]
	menu.quit_requested.connect(func() -> void: quits[0] += 1)
	menu.handle_event("back")
	expect_eq(quits[0], 1, "Back on Main asks to quit (the reference Escape rule)")
	menu.free()


## --- save/load page ---------------------------------------------------------------


func test_save_load_rows_from_slot_data() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	menu.set_slots([
		{"slot": 0, "mission": "A1M1", "objective": "OBJ 2", "label": "AUTOSAVE"},
		{"slot": 3, "mission": "A2M1", "objective": "", "label": "MANUAL"},
	])
	menu.show_page("saveload")
	# mode + 2 slots + back
	expect_eq(menu.row_buttons["saveload"].size(), 4, "slot rows expanded from the store")
	expect_true((menu.row_buttons["saveload"][1] as Button).text.contains("A1M1"), "slot 0 mission shown")
	# Save mode rows are save actions.
	expect_eq(str(menu.row_data["saveload"][1].get("action", "")), "save_slot", "save mode action")
	# Right flips to load mode: rows become load actions.
	menu.handle_event("right")
	expect_eq(menu.slot_mode, 1, "right toggles to LOAD")
	menu.show_page("saveload")
	expect_eq(str(menu.row_data["saveload"][1].get("action", "")), "load_slot", "load mode action")
	# An empty slot is disabled in load mode.
	menu.set_slots([
		{"slot": 0, "mission": "A1M1", "objective": "", "label": ""},
		{"slot": 4, "mission": "", "objective": "", "label": ""},
	])
	menu.show_page("saveload")
	expect_false((menu.row_buttons["saveload"][1] as Button).disabled, "occupied slot enabled")
	expect_true((menu.row_buttons["saveload"][2] as Button).disabled, "empty slot disabled in LOAD")
	# No saves: one labelled placeholder row.
	menu.set_slots([])
	menu.show_page("saveload")
	expect_eq(menu.row_buttons["saveload"].size(), 3, "mode + placeholder + back")
	expect_true((menu.row_buttons["saveload"][1] as Button).text.contains("NO SAVES"), "empty label")
	menu.free()


func test_slots_signal_the_actions() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	menu.set_slots([{"slot": 2, "mission": "A1M1", "objective": "", "label": ""}])
	menu.show_page("saveload")
	var saves: Array = []
	var loads: Array = []
	menu.slot_save_requested.connect(func(slot: int) -> void: saves.append(slot))
	menu.slot_load_requested.connect(func(slot: int) -> void: loads.append(slot))
	menu.selected = 1
	menu.handle_event("accept")
	expect_eq(saves, [2], "save row emits the slot")
	menu.slot_mode = 1
	menu.show_page("saveload")
	menu.selected = 1
	menu.handle_event("accept")
	expect_eq(loads, [2], "load row emits the slot")
	menu.free()


## --- missions page ----------------------------------------------------------------


func test_missions_page_rows() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	menu.show_page("missions")
	expect_true((menu.row_buttons["missions"][0] as Button).text.contains("NO MISSIONS"),
		"empty placeholder")
	expect_true((menu.row_buttons["missions"][0] as Button).disabled, "empty placeholder disabled")
	menu.set_missions(["A1M1", "A2M1"])
	menu.show_page("missions")
	expect_eq(menu.row_buttons["missions"].size(), 3, "two missions + back")
	var requested: Array = []
	menu.mission_requested.connect(func(mission_id: String) -> void: requested.append(mission_id))
	menu.selected = 1
	menu.handle_event("accept")
	expect_eq(requested, ["A2M1"], "mission row emits the id")
	menu.free()


func test_missions_page_accepts_labelled_catalog_rows() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	menu.set_missions([
		{"id": "A1M1", "label": "A1M1  5 OBJ  117 TRG  st_sea_puertoprimobeach.blo"},
		{"id": "A1M2", "label": "A1M2  4 OBJ  24 TRG  a1m2_mission.blo"},
	])
	menu.show_page("missions")
	expect_eq(menu.row_buttons["missions"].size(), 3, "two labelled missions + back")
	expect_eq((menu.row_buttons["missions"][0] as Button).text,
		"A1M1  5 OBJ  117 TRG  st_sea_puertoprimobeach.blo", "the label is the row text")
	var requested: Array = []
	menu.mission_requested.connect(func(mission_id: String) -> void: requested.append(mission_id))
	menu.selected = 1
	menu.handle_event("accept")
	expect_eq(requested, ["A1M2"], "the dictionary row still emits its id")
	menu.free()


## --- W11.5 mission result ------------------------------------------------------------


func test_mission_result_screens() -> void:
	var menu := _make_menu()
	var retries: Array = [0]
	var nexts: Array = [0]
	var continues: Array = [0]
	menu.retry_requested.connect(func() -> void: retries[0] += 1)
	menu.next_mission_requested.connect(func() -> void: nexts[0] += 1)
	menu.result_continue_requested.connect(func() -> void: continues[0] += 1)

	menu.show_mission_result("complete", "A1M1", "A1M2")
	expect_true(menu.result_visible, "result visible")
	var overlay: Control = menu.get_node("MissionResult")
	expect_true(overlay.visible, "overlay shown")
	expect_eq((overlay.get_node("Center/Panel/Lines/Banner") as Label).text, "MISSION COMPLETE",
		"complete banner")
	expect_true((overlay.get_node("Center/Panel/Lines/Detail") as Label).text.contains("A1M1"),
		"finished mission shown")
	expect_false((overlay.get_node("Center/Panel/Lines/Buttons/NextMission") as Button).disabled,
		"next enabled when a next id exists")
	expect_eq(menu.result_next_mission(), "A1M2", "next id exposed")

	menu.result_action("retry")
	menu.result_action("next")
	menu.result_action("continue")
	expect_eq(retries[0], 1, "retry emitted")
	expect_eq(nexts[0], 1, "next emitted")
	expect_eq(continues[0], 1, "continue emitted")

	# Failed run with no next mission: Next is disabled and emits nothing.
	menu.show_mission_result("failed", "A1M1", "")
	expect_eq((overlay.get_node("Center/Panel/Lines/Banner") as Label).text, "MISSION FAILED",
		"failed banner")
	expect_true((overlay.get_node("Center/Panel/Lines/Buttons/NextMission") as Button).disabled,
		"next disabled without a next id")
	menu.result_action("next")
	expect_eq(nexts[0], 1, "disabled next emits nothing")

	menu.hide_mission_result()
	expect_false(menu.result_visible, "result hidden")
	expect_false(overlay.visible, "overlay hidden")
	menu.free()


func test_result_labels_from_the_plan() -> void:
	var menu := _make_menu()
	menu.configure({"result": {
		"banner_complete": "MISSION ACCOMPLISHED",
		"banner_failed": "MISSION LOST",
	}})
	menu.show_mission_result("complete", "A1M1", "")
	expect_eq((menu.get_node("MissionResult/Center/Panel/Lines/Banner") as Label).text,
			"MISSION ACCOMPLISHED", "the plan supplies the complete banner")
	menu.show_mission_result("failed", "A1M1", "")
	expect_eq((menu.get_node("MissionResult/Center/Panel/Lines/Banner") as Label).text,
			"MISSION LOST", "the plan supplies the failed banner")
	menu.free()


func test_mission_result_next_flow_uses_natural_order() -> void:
	# The result screen keeps the id the root resolved; the natural-order
	# helper lives in the bridge, so the menu only exposes it.
	var menu := _make_menu()
	menu.show_mission_result("complete", "A1M2", "A1M10")
	expect_eq(menu.result_next_mission(), "A1M10", "A1M10 follows A1M2 (natural order)")
	menu.hide_mission_result()
	menu.free()


## --- settings (W14.27 model) ---------------------------------------------------------


func test_settings_cycle_with_the_model() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	menu.show_page("video")
	var adjusted: Array = []
	menu.setting_adjusted.connect(func(setting_id: int, delta: int) -> void:
		adjusted.append([setting_id, delta]))
	menu.handle_event("right")
	expect_eq(adjusted, [[20, 1]], "right adjusts the paired setting id")
	expect_eq(int(menu.setting_indices.get(20, 0)), 1, "option index cycles")
	expect_eq(int(menu.settings_model().value_of("20")), 1, "the model holds the value")
	menu.handle_event("right")
	expect_eq(int(menu.setting_indices.get(20, 0)), 0, "option index wraps")
	menu.free()


func test_settings_model_carries_authored_provenance() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	var model = menu.settings_model()
	var item: Dictionary = model.item_for_setting(20)
	expect_eq(str(item.get("type", "")), "enum", "a radio row is an enum")
	expect_eq((item.get("options", []) as Array).size(), 2, "the authored option list")
	expect_eq((item.get("range", {}) as Dictionary).get("max", -1), 1, "range from the options")
	var provenance: Dictionary = item.get("provenance", {})
	expect_eq(str(provenance.get("options", "")), "decoded", "options are decoded")
	expect_eq(str(provenance.get("default", "")), "native", "the default is native")
	expect_eq(str(provenance.get("semantics", "")), "native", "semantics stay native")
	for key: String in model.items:
		expect_eq(str((model.item(key).get("provenance", {}) as Dictionary).get("semantics", "")),
			"native", "no value semantics are promoted: " + key)
	menu.free()


func test_hud_toggle_updates_the_model_and_emits() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	var toggles: Array = []
	menu.hud_toggled.connect(func(enabled: bool) -> void: toggles.append(enabled))
	menu.set_hud_on(true)
	menu._toggle_hud()
	expect_eq(toggles, [false], "the toggle is announced once")
	expect_eq(int(menu.settings_model().value_of(JCFrontendSettings.HUD_MASTER_KEY)), 0,
		"the model follows the HUD switch")
	menu._toggle_hud()
	expect_eq(toggles, [false, true], "the second toggle restores it")
	menu.free()


func test_reset_page_restores_defaults() -> void:
	var menu := _make_menu()
	menu.configure(_sample_plan(), {})
	var model = menu.settings_model()
	menu.show_page("video")
	menu.handle_event("right")
	expect_eq(int(model.value_of("20")), 1, "value moved")
	menu._reset_page_settings("video")
	expect_eq(int(model.value_of("20")), 0, "the page default is restored")
	expect_eq(int(menu.setting_indices.get(20, -1)), 0, "the mirror follows the reset")
	menu.free()
