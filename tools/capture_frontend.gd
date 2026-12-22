extends SceneTree

## Standalone front-end page capture driver (docs/known-gaps-plan.md C7,
## gate frontend.menu_oracle_shots).
##
## Usage (from the repository root, with the Godot binary on PATH or its
## absolute path; --script resolves against the godot project, so the tool
## path is ../tools/...):
##   godot --path godot --script ../tools/capture_frontend.gd -- \
##       --page=main --output=build/frontend_capture [--size=640x360]
##
## --page (or a bare first argument) is one of the nine front-end pages of
## godot/scripts/frontend_menu.gd PAGE_ORDER, in that order:
##   main options saveload missions general hud video audio controls
## --output is a directory, relative to the repository root (or res:// /
## user:// / absolute); the capture is written as <output>/<page>.png.
## --size is the viewport size (default 640x360, the oracle size).
##
## Deterministic navigation: the driver builds the same menu tree the game
## uses, applies the decoded frontend_pc.bl plan/art through the native bridge
## when it is available (JC_GAME_ROOT selects the installation; otherwise the
## labelled native fallback table is used), opens the requested page with
## show_page() and selection 0, waits a fixed number of frames and saves one
## PNG. No wall clock, no random input, no running mission or save state. The
## Missions page lists the shipped mission catalog rows (id, OBJ/TRG counts,
## resolved scene), the same deterministic archive-derived list the reference
## front end shows.
##
## Capture-or-skip: with the dummy renderer (the headless display server or an
## empty adapter name) no frame can be presented, so the driver prints
##   frontend capture: SKIP (<reason>) page=<page>: ...
## and exits 0 without writing anything. A real capture needs a desktop GPU.
##
## Comparing against the oracle: tools/frontend_oracle_compare.py reads
## <oracle>/<page>.ppm and <capture>/<page>.png. The oracle PPMs come from the
## jcause remaster frontend viewer and live OUTSIDE this repository:
##   ORACLE_DIR="${TMPDIR:-/tmp}/justgodot_frontend_oracle"
##   mkdir -p "$ORACLE_DIR"
##   for page in main options saveload missions general hud video audio controls; do
##     <jcause-tree>/build-remaster/jc2026_viewer \
##       --frontend --headless --menu-config off --no-audio \
##       --menu-background off --menu-page "$page" --menu-select 0 \
##       --window-size 640x360 --stop-after-frames 1 \
##       --screenshot "$ORACLE_DIR/$page.ppm" --root "$JC_GAME_ROOT"
##   done
## Never commit oracle images or captures: both directories are external
## (or the ignored build/ tree).

const JCFrontendMenu = preload("res://scripts/frontend_menu.gd")

const DEFAULT_SIZE := Vector2i(640, 360)
const DEFAULT_OUTPUT_DIR := "res://../build/frontend_capture"
## Rendered frames before the PNG: fonts and Controls settle in the first
## frames; the count is fixed so repeated runs are byte-identical.
const WARMUP_FRAMES := 4
const PAGE_FLAG := "--page"
const OUTPUT_FLAG := "--output"
const SIZE_FLAG := "--size"

var _page: String = "main"
var _output_dir: String = DEFAULT_OUTPUT_DIR
var _size: Vector2i = DEFAULT_SIZE
var _started: bool = false
var _frames_left: int = WARMUP_FRAMES
var _viewport: SubViewport = null
## The bridge instance used for the plan/art read (kept for the Missions page
## catalog rows); null when the extension or installation is unavailable.
var _bridge: RefCounted = null


## Parses the user args (after `--`). Pure: identical input -> identical
## Dictionary. Unknown flags are ignored; the first bare arg is the page.
static func parse_args(args: PackedStringArray,
		defaults: Dictionary = {}) -> Dictionary:
	var options: Dictionary = {
		"page": str(defaults.get("page", "main")),
		"output": str(defaults.get("output", DEFAULT_OUTPUT_DIR)),
		"size": defaults.get("size", DEFAULT_SIZE),
	}
	var index: int = 0
	while index < args.size():
		var arg: String = args[index]
		if arg.begins_with(PAGE_FLAG + "="):
			options["page"] = arg.substr(PAGE_FLAG.length() + 1)
		elif arg.begins_with(OUTPUT_FLAG + "="):
			options["output"] = arg.substr(OUTPUT_FLAG.length() + 1)
		elif arg.begins_with(SIZE_FLAG + "="):
			var size := parse_size(arg.substr(SIZE_FLAG.length() + 1))
			if size.x > 0 and size.y > 0:
				options["size"] = size
		elif arg == PAGE_FLAG and index + 1 < args.size():
			index += 1
			options["page"] = args[index]
		elif arg == OUTPUT_FLAG and index + 1 < args.size():
			index += 1
			options["output"] = args[index]
		elif arg == SIZE_FLAG and index + 1 < args.size():
			index += 1
			var size_value := parse_size(args[index])
			if size_value.x > 0 and size_value.y > 0:
				options["size"] = size_value
		elif not arg.begins_with("--") and index == 0:
			options["page"] = arg
		index += 1
	return options


## "WxH" -> Vector2i; malformed input -> (0, 0) (the caller keeps the default).
static func parse_size(text: String) -> Vector2i:
	var parts := text.split("x")
	if parts.size() != 2:
		return Vector2i.ZERO
	return Vector2i(parts[0].to_int(), parts[1].to_int())


## True when this process has a real rendering driver. The headless display
## server runs the dummy renderer (empty adapter name); a desktop GPU host
## reports its adapter. Nothing is ever claimed captured when this is false.
static func rendering_available() -> bool:
	return skip_reason().is_empty()


## Labelled reason for the skip path ("" when rendering is available).
static func skip_reason() -> String:
	if DisplayServer.get_name() == "headless":
		return "headless display server (dummy renderer)"
	var adapter: String = RenderingServer.get_video_adapter_name()
	if adapter.is_empty() or adapter == "Dummy":
		return "no rendering adapter"
	return ""


## Absolute output directory. res:// / user:// are globalized by the engine;
## a plain relative path is repository-root relative (the project is godot/),
## so `--output=build/frontend_capture` never lands inside the godot/ tree.
static func output_dir_absolute(path: String) -> String:
	if path.begins_with("res://") or path.begins_with("user://"):
		return ProjectSettings.globalize_path(path)
	if path.is_absolute_path():
		return path
	var project_dir: String = ProjectSettings.globalize_path("res://")
	return project_dir.path_join("..").path_join(path).simplify_path()


func _process(_delta: float) -> bool:
	if not _started:
		_started = true
		var options: Dictionary = parse_args(OS.get_cmdline_user_args())
		_page = str(options.get("page", "main"))
		_output_dir = str(options.get("output", DEFAULT_OUTPUT_DIR))
		_size = options.get("size", DEFAULT_SIZE)
		if not JCFrontendMenu.PAGE_ORDER.has(_page):
			print("frontend capture: ERROR (unknown page '%s'; expected one of %s)" % [
				_page, ", ".join(PackedStringArray(JCFrontendMenu.PAGE_ORDER))])
			quit(2)
			return true
		var reason: String = skip_reason()
		if not reason.is_empty():
			print("frontend capture: SKIP (%s) page=%s: no frame can be presented; run on a desktop GPU." % [
				reason, _page])
			quit(0)
			return true
		_setup()
		return false
	if _viewport == null:
		return true
	_frames_left -= 1
	if _frames_left > 0:
		return false
	_capture()
	return true


## Builds the offscreen viewport and the same menu tree the game uses.
func _setup() -> void:
	_viewport = SubViewport.new()
	_viewport.name = "FrontendCaptureViewport"
	_viewport.size = _size
	_viewport.transparent_bg = false
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	get_root().add_child(_viewport)

	var menu: JCFrontendMenu = JCFrontendMenu.new()
	menu.name = "FrontendCapture"
	_viewport.add_child(menu)
	menu.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	menu.ensure_built()
	var plan_art: Dictionary = frontend_plan_art()
	menu.configure(plan_art.get("plan", {}), plan_art.get("art", {}))
	# Empty save slots keep the rows deterministic (no save state). The
	# Missions page carries the shipped catalog rows (the same reference list
	# the original front end shows: id, OBJ/TRG counts, scene), which are
	# archive-derived and deterministic.
	menu.set_slots([])
	var mission_rows: Array = []
	if _page == "missions" and _bridge != null and _bridge.has_method("frontend_mission_rows"):
		mission_rows = _bridge.frontend_mission_rows()
	menu.set_missions(mission_rows)
	menu.open()
	menu.show_page(_page)
	menu.selected = 0
	print("frontend capture: page=%s plan=%s art=%s size=%dx%d warmup=%d" % [
		_page, str(plan_art.get("plan_source", "fallback")),
		str(plan_art.get("art_source", "fallback")), _size.x, _size.y,
		WARMUP_FRAMES])


## Reads the decoded plan/art through the native bridge when it is available.
## Never throws: without the extension or a bootable installation the menu
## keeps its labelled native fallback table.
func frontend_plan_art() -> Dictionary:
	var result: Dictionary = {
		"plan": {}, "art": {},
		"plan_source": "fallback", "art_source": "fallback",
	}
	if not ClassDB.class_exists("JCGameBridge"):
		return result
	var bridge := ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null or not bridge.has_method("boot"):
		return result
	_bridge = bridge
	var booted: Dictionary = bridge.boot(OS.get_environment("JC_GAME_ROOT"))
	if str(booted.get("disposition", "")) != "ok":
		return result
	if bridge.has_method("frontend_plan"):
		var plan: Dictionary = bridge.frontend_plan()
		var pages: Variant = plan.get("pages", [])
		if pages is Array and not (pages as Array).is_empty():
			result["plan"] = plan
			result["plan_source"] = "decoded"
	if bridge.has_method("frontend_art"):
		var art: Dictionary = bridge.frontend_art()
		var textures: Variant = art.get("textures", {})
		if textures is Dictionary and not (textures as Dictionary).is_empty():
			result["art"] = art
			result["art_source"] = "bridge"
	return result


## Saves the presented frame and reports its path, size and SHA-256. An empty
## image is a labelled skip, never a fabricated capture.
func _capture() -> void:
	var image: Image = _viewport.get_texture().get_image()
	if image == null or image.is_empty():
		print("frontend capture: SKIP (empty viewport image) page=%s" % _page)
		quit(0)
		return
	var directory: String = output_dir_absolute(_output_dir)
	var make_error: Error = DirAccess.make_dir_recursive_absolute(directory)
	if make_error != OK:
		print("frontend capture: ERROR (cannot create %s: %s)" % [
			directory, error_string(make_error)])
		quit(2)
		return
	var path: String = directory.path_join(_page + ".png")
	var save_error: Error = image.save_png(path)
	if save_error != OK:
		print("frontend capture: ERROR (cannot write %s: %s)" % [
			path, error_string(save_error)])
		quit(2)
		return
	print("frontend capture: page=%s path=%s size=%dx%d sha256=%s" % [
		_page, path, image.get_width(), image.get_height(),
		FileAccess.get_sha256(path)])
	quit(0)
