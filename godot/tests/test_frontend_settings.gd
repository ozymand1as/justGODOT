extends "res://tests/test_case.gd"

## Tests for the W14.27 front-end settings model
## (godot/scripts/frontend_settings.gd): the page -> item -> type/range/default
## shape built from the W11.2 plan rows, the provenance split (authored option
## lists and spinner steps decoded; default and value semantics native), the
## user://-only persistence round trip, a fresh profile falling back to
## defaults, range clamping, the native application targets and page resets.
##
## Every file this suite writes lives under user:// and is removed afterwards;
## the model records the paths it opens so a write outside user:// would fail
## the opened-path assertion.

const JCFrontendSettings = preload("res://scripts/frontend_settings.gd")

const TEST_DIR := "user://tests/frontend_settings"


## A representative slice of the shipped settings rows (the bridge report
## shape): radios with authored option lists, spinners with an authored step
## and width, one row without either, and the native HUD master row the menu
## adds itself.
func _sample_rows() -> Dictionary:
	return {
		"video": [
			{"id": "video.row0", "label": "Post Effects", "action": "adjust_setting",
				"setting_id": 20, "value_x": 0.38375, "options": ["Off", "On"]},
			{"id": "video.row7", "label": "Scene Complexity", "action": "adjust_setting",
				"setting_id": 17, "value_x": 0.38375, "options": ["Low", "Medium", "High"]},
		],
		"audio": [
			{"id": "audio.row0", "label": "Music volume", "action": "adjust_setting",
				"setting_id": 1, "value_x": 0.368, "value_width": 0.175, "value_step": 0.05},
			{"id": "audio.row1", "label": "Dialogue volume", "action": "adjust_setting",
				"setting_id": 2, "value_x": 0.368, "value_width": 0.175, "value_step": 0.05},
			{"id": "audio.row2", "label": "Effects volume", "action": "adjust_setting",
				"setting_id": 0, "value_x": 0.368, "value_width": 0.175, "value_step": 0.05},
		],
		"general": [
			{"id": "general.row0", "label": "Action camera", "action": "adjust_setting",
				"setting_id": 4},
		],
	}


func _prepare_dir() -> String:
	remove_tree(TEST_DIR)
	DirAccess.make_dir_recursive_absolute(TEST_DIR)
	return TEST_DIR


func _model() -> JCFrontendSettings:
	var model := JCFrontendSettings.new()
	model.build(_sample_rows())
	return model


func test_model_shape_and_provenance() -> void:
	begin_test("test_model_shape_and_provenance")
	var model = _model()
	expect_eq((model.page_items("video") as Array).size(), 2, "video carries its two rows")
	var post: Dictionary = model.item_for_setting(20)
	expect_eq(str(post.get("type", "")), "enum", "a radio row is an enum")
	expect_eq(str(post.get("page", "")), "video", "the item remembers its page")
	expect_eq((post.get("options", []) as Array), ["Off", "On"], "the authored options")
	expect_eq(int((post.get("range", {}) as Dictionary).get("max", -1)), 1, "range from options")
	expect_eq(int(post.get("default", -1)), 0, "the native default is the first option")
	var post_provenance: Dictionary = post.get("provenance", {})
	expect_eq(str(post_provenance.get("type", "")), "decoded", "the radio type is decoded")
	expect_eq(str(post_provenance.get("options", "")), "decoded", "options are decoded")
	expect_eq(str(post_provenance.get("default", "")), "native", "the default is native")
	expect_eq(str(post_provenance.get("semantics", "")), "native", "semantics stay native")

	var music: Dictionary = model.item_for_setting(1)
	expect_eq(str(music.get("type", "")), "range", "a spinner row is a range")
	expect_true(absf(float((music.get("range", {}) as Dictionary).get("step", 0.0)) - 0.05) < 1e-6,
		"the authored spinner step")
	expect_true(absf(float(music.get("default", 0.0)) - 1.0) < 1e-6,
		"the native volume default is full")

	var camera: Dictionary = model.item_for_setting(4)
	expect_eq(str(camera.get("type", "")), "native", "no authored radio/spinner: native")
	expect_eq(str((camera.get("provenance", {}) as Dictionary).get("type", "")), "native",
		"the native type is labelled")

	var hud: Dictionary = model.item(JCFrontendSettings.HUD_MASTER_KEY)
	expect_eq(str(hud.get("type", "")), "toggle", "the HUD master is a toggle")
	expect_eq(int(hud.get("default", -1)), 1, "the HUD starts on")
	expect_eq(str((hud.get("apply", {}) as Dictionary).get("target", "")), "hud",
		"the HUD master maps to the HUD")

	# The core honesty rule: no value semantics are ever promoted.
	for key: String in model.items:
		var item: Dictionary = model.item(key)
		expect_eq(str((item.get("provenance", {}) as Dictionary).get("semantics", "")),
			"native", "semantics stay native: " + key)
		expect_not_empty(str(item.get("semantics_note", "")), "every item explains itself: " + key)


func test_fresh_profile_keeps_defaults() -> void:
	begin_test("test_fresh_profile_keeps_defaults")
	var dir := _prepare_dir()
	var path := dir.path_join("fresh.cfg")
	var model = _model()
	expect_false(model.load(path), "a missing profile is not an error, it is defaults")
	expect_eq(int(model.value_of("20")), 0, "the enum default")
	expect_true(absf(float(model.value_of("1")) - 1.0) < 1e-6, "the range default")
	expect_eq(int(model.value_of(JCFrontendSettings.HUD_MASTER_KEY)), 1, "the HUD default")
	expect_not_empty(str(model.last_error), "the missing file is reported")
	remove_tree(dir)


func test_round_trip_persistence() -> void:
	begin_test("test_round_trip_persistence")
	var dir := _prepare_dir()
	var path := dir.path_join("roundtrip.cfg")
	var model = _model()
	model.set_value("20", 1)
	model.set_value("17", 2)
	model.set_value("1", 0.35)
	model.set_value(JCFrontendSettings.HUD_MASTER_KEY, 0)
	expect_true(model.save(path), "the profile saves")
	expect_true(FileAccess.file_exists(path), "the file exists")

	var reloaded = _model()
	expect_true(reloaded.load(path), "the profile loads")
	expect_eq(int(reloaded.value_of("20")), 1, "enum round-trips")
	expect_eq(int(reloaded.value_of("17")), 2, "the second enum round-trips")
	expect_true(absf(float(reloaded.value_of("1")) - 0.35) < 1e-6, "range round-trips")
	expect_eq(int(reloaded.value_of(JCFrontendSettings.HUD_MASTER_KEY)), 0,
		"the HUD toggle round-trips")
	remove_tree(dir)


func test_no_write_outside_user() -> void:
	begin_test("test_no_write_outside_user")
	var dir := _prepare_dir()
	var path := dir.path_join("outside.cfg")
	var model = _model()
	expect_eq(model.path, "user://settings.cfg", "the default profile lives in user://")
	model.save(path)
	model.load(path)
	expect_true(model.opened_paths.size() >= 2, "the model records every opened path")
	for opened: String in model.opened_paths:
		expect_true(opened.begins_with("user://"), "opened only under user://: " + opened)
	# The project directory stays untouched: no settings file appears there.
	var project_dir := ProjectSettings.globalize_path("res://")
	var before: Dictionary = snapshot_files(project_dir)
	model.save(path)
	var after: Dictionary = snapshot_files(project_dir)
	expect_eq(after, before, "the project directory is unchanged")
	expect_false(FileAccess.file_exists("res://settings.cfg"), "no res:// settings file")
	remove_tree(dir)


func test_out_of_range_values_are_clamped() -> void:
	begin_test("test_out_of_range_values_are_clamped")
	var dir := _prepare_dir()
	var path := dir.path_join("clamped.cfg")
	var config := ConfigFile.new()
	config.set_value(JCFrontendSettings.SECTION, "20", 99)
	config.set_value(JCFrontendSettings.SECTION, "1", -3.0)
	config.set_value(JCFrontendSettings.SECTION, "unknown", 1)
	config.save(path)
	var model = _model()
	expect_true(model.load(path), "the file loads")
	expect_eq(int(model.value_of("20")), 1, "an enum clamps to its last option")
	expect_true(absf(float(model.value_of("1"))) < 1e-6, "a range clamps to its minimum")
	expect_false(model.items.has("unknown"), "an unknown key is ignored")
	remove_tree(dir)


func test_apply_dispatch_uses_native_targets() -> void:
	begin_test("test_apply_dispatch_uses_native_targets")
	var model = _model()
	var seen: Array = []
	var appliers := {
		"hud": func(value: Variant, _item: Dictionary) -> void: seen.append(["hud", value]),
		"audio_music": func(value: Variant, _item: Dictionary) -> void: seen.append(["music", value]),
		"lod_scale": func(value: Variant, _item: Dictionary) -> void: seen.append(["lod", value]),
	}
	var applied: Array = model.apply_all(appliers)
	expect_eq(seen.size(), 3, "one call per mapped item with an applier")
	expect_eq(applied.size(), 3, "one applied record per call")
	expect_eq(str((applied[0] as Dictionary).get("target", "")), "lod_scale",
		"the model keeps the page/item order (video before audio before hud)")
	var targets: Array = []
	for entry: Dictionary in model.items.values():
		var target := str((entry.get("apply", {}) as Dictionary).get("target", ""))
		if not target.is_empty():
			targets.append(target)
	expect_true(targets.has("audio_music"), "the music spinner maps to the Music bus")
	expect_true(targets.has("audio_sfx"), "the effects spinner maps to the SFX bus")
	expect_true(targets.has("audio_dialogue"), "the dialogue spinner maps to Dialogue")
	expect_true(targets.has("lod_scale"), "scene complexity maps to the LOD scale")
	expect_true(targets.has("shadow"), "post effects maps to the shadow switch")


func test_reset_page_and_all() -> void:
	begin_test("test_reset_page_and_all")
	var model = _model()
	model.set_value("20", 1)
	model.set_value("17", 2)
	model.reset_page("video")
	expect_eq(int(model.value_of("20")), 0, "the page reset restores the enum")
	expect_eq(int(model.value_of("17")), 0, "the page reset restores the choice")
	model.set_value("1", 0.2)
	model.reset_all()
	expect_true(absf(float(model.value_of("1")) - 1.0) < 1e-6, "the full reset restores the range")


func test_value_text_keeps_authored_labels() -> void:
	begin_test("test_value_text_keeps_authored_labels")
	var model = _model()
	expect_eq(model.value_text("20"), "Off", "the authored option label")
	model.adjust("20", 1)
	expect_eq(model.value_text("20"), "On", "the next authored label")
	model.adjust("20", 1)
	expect_eq(model.value_text("20"), "Off", "an enum wraps")
	expect_eq(model.value_text("1"), "100%", "a range shows its percentage")
	model.adjust("1", -2)
	expect_eq(model.value_text("1"), "90%", "a range moves by the authored step")
	model.adjust("1", -100)
	expect_eq(model.value_text("1"), "0%", "a range clamps at zero")
	expect_eq(model.value_text("4"), "", "a native row has no authored value column")


func test_lod_and_shadow_native_helpers() -> void:
	begin_test("test_lod_and_shadow_native_helpers")
	var model = _model()
	expect_true(absf(model.lod_distance_scale(0) - 0.5) < 1e-6, "low complexity halves LOD")
	expect_true(absf(model.lod_distance_scale(1) - 1.0) < 1e-6, "medium keeps the bands")
	expect_true(absf(model.lod_distance_scale(2) - 1.5) < 1e-6, "high extends the bands")
	expect_true(absf(model.lod_distance_scale(99) - 1.5) < 1e-6, "an unknown index clamps")
	expect_false(model.shadow_enabled(0), "post effects off keeps the shadow A/B off")
	expect_true(model.shadow_enabled(1), "post effects on enables the shadow A/B")
