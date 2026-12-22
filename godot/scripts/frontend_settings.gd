extends RefCounted

## W14.27 front-end settings model (docs/known-gaps-plan.md E4).
##
## Contract:
##   Inputs: build(rows_by_page) with the W11.2 plan rows (frontend_menu.gd
##   feeds every page's item list, plan or native fallback); values through
##   set_value()/adjust(); persistence through save()/load(); application
##   through apply_all(appliers) with the caller's target -> Callable table.
##   Outputs: page -> ordered item list, each item
##   {page, id, setting_id, key, label, type, options, range, default,
##   provenance, semantics_note, apply}, plus the current value map.
##   Errors: no path throws. A missing or malformed settings file leaves the
##   defaults and reports last_error; an unknown key is ignored.
##   Provenance: type/range/options are "decoded" when frontend_pc.bl authored
##   them (CGuiRadioBtnGrp option lists, CGuiSpinner step and value-column
##   width); a row without an authored radio/spinner is "native". The spinner
##   height is a layout fact owned by the menu renderer, not a value. The
##   default is always "native": the shipped layout carries no selected value.
##   Value SEMANTICS are always "native" - what an option does in the original
##   is not decoded, so no passing test can promote one.
##   Persistence: one ConfigFile at user://settings.cfg (never the install).
##   Every opened path is recorded in opened_paths so a test can assert that
##   nothing outside user:// is touched.
##   Determinism: page and item order follow the caller's row order; no wall
##   clock, no random source.

## The only settings file the game writes (a user:// path, never the install).
const SETTINGS_PATH: String = "user://settings.cfg"
const SECTION: String = "settings"
const CONFIG_VERSION: int = 1
## The native HUD master toggle (the Options page row, not an authored radio).
const HUD_MASTER_KEY: String = "native:options.hud_master"

## Native application targets: which existing runtime consumer a value drives.
## The mapping itself is native (the original's effect per option is not
## decoded); the value range/options stay the authored ones.
const APPLY_TARGETS: Dictionary = {
	"native:options.hud_master": {
		"target": "hud",
		"note": "front-end HUD master -> in-game HUD visibility",
	},
	"0": {
		"target": "audio_sfx",
		"note": "Effects volume -> SFX bus gain",
	},
	"1": {
		"target": "audio_music",
		"note": "Music volume -> Music bus gain",
	},
	"2": {
		"target": "audio_dialogue",
		"note": "Dialogue volume -> Dialogue bus gain",
	},
	"17": {
		"target": "lod_scale",
		"note": "Scene Complexity -> native prop LOD distance scale",
	},
	"20": {
		"target": "shadow",
		"note": "Post Effects -> the existing A/B projected-shadow switch (no authored shadow option exists)",
	},
}

## Scene Complexity option index -> native prop LOD distance scale. Larger
## means the switch to a coarser mesh happens farther away.
const LOD_DISTANCE_SCALES: Array[float] = [0.5, 1.0, 1.5]

## The settings file path (tests point it at an isolated user:// file).
var path: String = SETTINGS_PATH
## page name -> Array of item dictionaries, in the authored/caller order.
var pages: Dictionary = {}
## item key -> item dictionary (shared by every row with the same setting id).
var items: Dictionary = {}
## item key -> current value (int for enum/toggle, float for range).
var values: Dictionary = {}
## Every path passed to a file API, in call order.
var opened_paths: Array[String] = []
## The last persistence error ("" after a success).
var last_error: String = ""


## Builds the model from the W11.2 page rows (page -> Array[Dictionary]).
## Values already held for a key survive a rebuild (a plan refresh keeps the
## player's choices); new keys start at their default.
func build(rows_by_page: Dictionary) -> void:
	var previous := values.duplicate(true)
	pages.clear()
	items.clear()
	for page_name: Variant in rows_by_page:
		var page := str(page_name)
		var page_items: Array = []
		var rows: Variant = rows_by_page[page_name]
		if rows is Array:
			for row_value: Variant in rows:
				if not (row_value is Dictionary):
					continue
				var row: Dictionary = row_value
				var setting_id := int(row.get("setting_id", -1))
				if setting_id < 0:
					continue
				var key := str(setting_id)
				if not items.has(key):
					items[key] = _make_item(page, row, setting_id, key)
				page_items.append(items[key])
		pages[page] = page_items
	# The HUD master toggle is a native Options row (action toggle_hud), so it
	# is appended to that page's model explicitly.
	var hud_item := _make_hud_master_item()
	items[HUD_MASTER_KEY] = hud_item
	if not pages.has("options"):
		pages["options"] = []
	(pages["options"] as Array).append(hud_item)
	values.clear()
	for key: String in items:
		var item: Dictionary = items[key]
		values[key] = _clamp_value(item, previous.get(key, item.get("default", 0)))


## One item of one page, by key ({} when unknown).
func item(key: String) -> Dictionary:
	return items.get(key, {})


## The first item paired with an authored setting id ({} when none).
func item_for_setting(setting_id: int) -> Dictionary:
	return item(str(setting_id))


## The items of one page in order.
func page_items(page_name: String) -> Array:
	return pages.get(page_name, [])


## The current value of one item (its default when unset).
func value_of(key: String) -> Variant:
	if values.has(key):
		return values[key]
	return items.get(key, {}).get("default", 0)


## Stores a value, clamped to the item's range. False for an unknown key.
func set_value(key: String, value: Variant) -> bool:
	var entry := item(key)
	if entry.is_empty():
		return false
	values[key] = _clamp_value(entry, value)
	return true


## Moves a value by `delta` (enum/toggle wraps, range clamps at its ends).
## Returns the new value, or null for an unknown key.
func adjust(key: String, delta: int) -> Variant:
	var entry := item(key)
	if entry.is_empty():
		return null
	var kind := str(entry.get("type", "native"))
	var range: Dictionary = entry.get("range", {})
	var current: Variant = value_of(key)
	if kind == "range":
		var step := float(range.get("step", 0.05))
		var moved := clampf(float(current) + step * float(delta), float(range.get("min", 0.0)),
				float(range.get("max", 1.0)))
		values[key] = moved
		return moved
	var minimum := int(range.get("min", 0))
	var maximum := int(range.get("max", 1))
	var count := maximum - minimum + 1
	var index := (int(current) - minimum + delta) % count
	if index < 0:
		index += count
	values[key] = minimum + index
	return values[key]


## Restores one page's items to their defaults.
func reset_page(page_name: String) -> void:
	for entry: Variant in page_items(page_name):
		var item_entry: Dictionary = entry
		values[str(item_entry.get("key", ""))] = item_entry.get("default", 0)


## Restores every item to its default.
func reset_all() -> void:
	for key: String in items:
		values[key] = items[key].get("default", 0)


## The display text of one value: an authored option label, a percentage for a
## spinner, ON/OFF for the native HUD toggle, "" for a row with no value column.
func value_text(key: String) -> String:
	var entry := item(key)
	if entry.is_empty():
		return ""
	var kind := str(entry.get("type", "native"))
	if kind == "enum":
		var options: Array = entry.get("options", [])
		if options.is_empty():
			return ""
		return str(options[clampi(int(value_of(key)), 0, options.size() - 1)])
	if kind == "range":
		return "%d%%" % int(round(float(value_of(key)) * 100.0))
	if kind == "toggle":
		return "ON" if int(value_of(key)) >= 1 else "OFF"
	return ""


## Writes the current values to `target` (default: this model's path).
## Returns false and fills last_error on failure; never throws.
func save(target: String = "") -> bool:
	var file_path := target if not target.is_empty() else path
	opened_paths.append(file_path)
	var config := ConfigFile.new()
	config.set_value(SECTION, "version", CONFIG_VERSION)
	for key: String in items:
		config.set_value(SECTION, key, value_of(key))
	var error := config.save(file_path)
	last_error = "" if error == OK else error_string(error)
	return error == OK


## Reads values from `target` (default: this model's path). A missing file
## keeps the defaults and returns false. Unknown keys are ignored and known
## keys are clamped to the model's range.
func load(target: String = "") -> bool:
	var file_path := target if not target.is_empty() else path
	opened_paths.append(file_path)
	if not FileAccess.file_exists(file_path):
		last_error = "no settings file: " + file_path
		return false
	var config := ConfigFile.new()
	var error := config.load(file_path)
	if error != OK:
		last_error = error_string(error)
		return false
	for key: String in items:
		if config.has_section_key(SECTION, key):
			values[key] = _clamp_value(items[key], config.get_value(SECTION, key))
	last_error = ""
	return true


## Applies every mapped value through `appliers` (target -> Callable(value,
## item)). Returns one {key, target, value} record per call, in item order.
func apply_all(appliers: Dictionary) -> Array:
	var applied: Array = []
	for key: String in items:
		var record := apply_one(key, appliers)
		if not record.is_empty():
			applied.append(record)
	return applied


## Applies one item through `appliers`; {} when the item has no mapped target
## or the target has no applier.
func apply_one(key: String, appliers: Dictionary) -> Dictionary:
	var entry := item(key)
	if entry.is_empty():
		return {}
	var target := str(entry.get("apply", {}).get("target", ""))
	if target.is_empty() or not appliers.has(target):
		return {}
	var handler: Callable = appliers[target]
	var value: Variant = value_of(key)
	handler.call(value, entry)
	return {"key": key, "target": target, "value": value}


## Scene Complexity option index -> native LOD distance scale.
func lod_distance_scale(index: int) -> float:
	return LOD_DISTANCE_SCALES[clampi(index, 0, LOD_DISTANCE_SCALES.size() - 1)]


## Post Effects option index -> the existing A/B projected-shadow switch.
func shadow_enabled(index: int) -> bool:
	return index >= 1


## The whole model as plain data (deterministic field order; for reports).
func to_dictionary() -> Dictionary:
	var rows: Array = []
	for key: String in items:
		var entry: Dictionary = items[key]
		rows.append({
			"key": key,
			"page": str(entry.get("page", "")),
			"id": str(entry.get("id", "")),
			"type": str(entry.get("type", "")),
			"value": value_of(key),
			"default": entry.get("default", 0),
			"provenance": (entry.get("provenance", {}) as Dictionary).duplicate(true),
		})
	return {"path": path, "items": rows}


## --- construction ---------------------------------------------------------


func _make_item(page: String, row: Dictionary, setting_id: int, key: String) -> Dictionary:
	var options: Array = []
	var raw_options: Variant = row.get("options", [])
	if raw_options is Array:
		for option: Variant in raw_options:
			options.append(str(option))
	var step := float(row.get("value_step", 0.0))
	var item := {
		"page": page,
		"id": str(row.get("id", "")),
		"setting_id": setting_id,
		"key": key,
		"label": str(row.get("label", "")),
		"type": "native",
		"options": options,
		"range": {"min": 0, "max": 1, "step": 1},
		"default": 0,
		"provenance": {
			"type": "native",
			"range": "native",
			"options": "native",
			"default": "native",
			"semantics": "native",
		},
		"semantics_note": "original effect undecoded; the port keeps a native value",
		"apply": {},
		"layout": {
			"value_x": float(row.get("value_x", 0.0)),
			"value_width": float(row.get("value_width", 0.0)),
			"value_step": step,
		},
	}
	if not options.is_empty():
		item["type"] = "enum"
		item["range"] = {"min": 0, "max": options.size() - 1, "step": 1}
		item["default"] = 0
		item["provenance"] = {
			"type": "decoded",
			"range": "decoded",
			"options": "decoded",
			"default": "native",
			"semantics": "native",
		}
		item["semantics_note"] = (
			"authored CGuiRadioBtnGrp option list; what each option changes is not decoded")
	elif step > 0.0:
		item["type"] = "range"
		item["range"] = {"min": 0.0, "max": 1.0, "step": step}
		# A native default: full volume is the usable choice, and the shipped
		# settings.txt starts at 1.0 (it is user-editable, so it is not the
		# decoded default).
		item["default"] = 1.0
		item["provenance"] = {
			"type": "decoded",
			"range": "decoded",
			"options": "native",
			"default": "native",
			"semantics": "native",
		}
		item["semantics_note"] = (
			"authored CGuiSpinner step and value-column width; what the fraction changes is not decoded")
	var apply: Variant = APPLY_TARGETS.get(key, {})
	if apply is Dictionary and not (apply as Dictionary).is_empty():
		item["apply"] = {
			"target": str((apply as Dictionary).get("target", "")),
			"provenance": "native",
			"note": str((apply as Dictionary).get("note", "")),
		}
	return item


func _make_hud_master_item() -> Dictionary:
	var item := {
		"page": "options",
		"id": "options.hud_master",
		"setting_id": -1,
		"key": HUD_MASTER_KEY,
		"label": "GAME HUD",
		"type": "toggle",
		"options": [],
		"range": {"min": 0, "max": 1, "step": 1},
		"default": 1,
		"provenance": {
			"type": "native",
			"range": "native",
			"options": "native",
			"default": "native",
			"semantics": "native",
		},
		"semantics_note": "native Options row (action toggle_hud); the HUD master switch",
		"apply": {},
		"layout": {"value_x": 0.0, "value_width": 0.0, "value_step": 0.0},
	}
	var apply: Variant = APPLY_TARGETS.get(HUD_MASTER_KEY, {})
	if apply is Dictionary:
		item["apply"] = {
			"target": str((apply as Dictionary).get("target", "")),
			"provenance": "native",
			"note": str((apply as Dictionary).get("note", "")),
		}
	return item


## Clamps one stored/loaded value to the item's declared range.
func _clamp_value(entry: Dictionary, value: Variant) -> Variant:
	var range: Dictionary = entry.get("range", {})
	var kind := str(entry.get("type", "native"))
	if kind == "range":
		return clampf(float(value), float(range.get("min", 0.0)), float(range.get("max", 1.0)))
	return clampi(int(value), int(range.get("min", 0)), int(range.get("max", 1)))
