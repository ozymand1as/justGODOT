extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W13.4 diagnostics dump (docs/playability-plan.md W13.4): the
## `--diagnostics` argument parsing, the canonical text layout, the
## installation write guard and the fixed-tick periodic cadence.
##
## Needs no native extension: without it the dump is a labelled unavailable
## block, never an empty file. With the extension the W13.2 report blocks are
## asserted. Headless-safe: it only writes under a temporary directory.


func _read_text(path: String) -> String:
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return ""
	var text := file.get_as_text()
	file.close()
	return text


func test_parse_diagnostics_args() -> void:
	begin_test("parse_diagnostics_args")
	var defaults: Dictionary = JCGameRoot.parse_diagnostics_args(PackedStringArray())
	expect_false(bool(defaults["enabled"]), "dump is off without the flag")
	expect_eq(String(defaults["output"]), "res://../build/diagnostics.txt",
		"default output is under build/")
	expect_eq(int(defaults["interval"]), 120, "default interval is one simulated second")

	var bare: Dictionary = JCGameRoot.parse_diagnostics_args(
		PackedStringArray(["--diagnostics"]))
	expect_true(bool(bare["enabled"]), "bare flag enables")
	expect_eq(String(bare["output"]), "res://../build/diagnostics.txt",
		"bare flag keeps the default path")

	var inline: Dictionary = JCGameRoot.parse_diagnostics_args(PackedStringArray([
		"--diagnostics=build/d.txt",
		"--diagnostics-interval=30",
		"--unrelated=1",
	]))
	expect_eq(String(inline["output"]), "build/d.txt", "inline path")
	expect_eq(int(inline["interval"]), 30, "interval override")

	var separate: Dictionary = JCGameRoot.parse_diagnostics_args(
		PackedStringArray(["--diagnostics", "build/e.txt"]))
	expect_eq(String(separate["output"]), "build/e.txt", "separate path")

	var clamped: Dictionary = JCGameRoot.parse_diagnostics_args(
		PackedStringArray(["--diagnostics-interval=-4"]))
	expect_eq(int(clamped["interval"]), 0, "negative interval clamps to 0")
	var malformed: Dictionary = JCGameRoot.parse_diagnostics_args(
		PackedStringArray(["--diagnostics-interval=fast"]))
	expect_eq(int(malformed["interval"]), 0, "malformed interval is 0 (boot + exit only)")


func test_dump_is_labelled_without_the_extension() -> void:
	begin_test("dump_is_labelled_without_the_extension")
	var dir: String = create_temp_dir("diagnostics_dump")
	if dir.is_empty():
		return
	var previous: String = set_game_root("")
	var root := JCGameRoot.new()
	root.initialize()
	var output: String = dir.path_join("diagnostics.txt")
	var dumped: Dictionary = root.dump_diagnostics(output)
	expect_eq(String(dumped.get("disposition", "")), "ok", "dump written")
	expect_eq(String(dumped.get("path", "")), output, "path reported")
	expect_true(int(dumped.get("bytes", 0)) > 0, "bytes reported")
	var text: String = _read_text(output)
	expect_true(text.begins_with("jc_diagnostics_dump\n"), "canonical header first")
	expect_true(text.contains("tick=0"), "tick line")
	if ClassDB.class_exists("JCGameBridge"):
		expect_true(text.contains("jc_diagnostics\n"), "native report block")
		expect_true(text.contains("state_hash=0x"), "canonical state hash line")
		expect_true(text.contains("jc_diagnostics_presentation\n"), "presentation block")
		expect_true(text.contains("presentation_only=1"), "presentation label")
		expect_true(text.contains("content record_count="), "content census line")
	else:
		expect_true(text.contains("disposition=unavailable"), "labelled unavailable")
		expect_true(text.contains("reason="), "reason named")
	root.free()
	set_game_root(previous)
	remove_tree(dir)


func test_dump_refuses_the_installation() -> void:
	begin_test("dump_refuses_the_installation")
	var dir: String = create_temp_dir("diagnostics_install")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	# The installation is read-only by contract: model it (no write bit) and
	# prove the guard refuses before touching the filesystem.
	if OS.get_name() != "Windows":
		OS.execute("chmod", ["-R", "a-w", dir])
	var names_before: Array[String] = list_file_names(dir)
	var snapshot_before: Dictionary = snapshot_files(dir)
	var previous: String = set_game_root(dir)
	var root := JCGameRoot.new()
	root.initialize()
	var output: String = dir.path_join("diagnostics.txt")
	var dumped: Dictionary = root.dump_diagnostics(output)
	expect_eq(String(dumped.get("disposition", "")), "error", "installation path refused")
	var reason: String = String((dumped.get("error", {}) as Dictionary).get("reason", ""))
	expect_true(reason.contains("installation"), "reason names the installation")
	expect_false(FileAccess.file_exists(output), "nothing written into the installation")
	# A nested path is refused the same way (the guard is prefix-based).
	var nested: Dictionary = root.dump_diagnostics(dir.path_join("build/diagnostics.txt"))
	expect_eq(String(nested.get("disposition", "")), "error", "nested installation path refused")
	expect_false(FileAccess.file_exists(dir.path_join("build")), "no directory created in the install")
	expect_eq(list_file_names(dir), names_before, "no file added to the installation")
	expect_eq(snapshot_files(dir), snapshot_before, "no installation file changed")
	root.free()
	set_game_root(previous)
	if OS.get_name() != "Windows":
		OS.execute("chmod", ["-R", "u+rwX", dir])
	remove_tree(dir)


func test_dump_unwritable_path_is_a_labelled_error() -> void:
	begin_test("dump_unwritable_path_is_a_labelled_error")
	var dir: String = create_temp_dir("diagnostics_unwritable")
	if dir.is_empty():
		return
	var previous: String = set_game_root("")
	var root := JCGameRoot.new()
	root.initialize()
	# The parent "blocker" is a regular file: the directory cannot be created
	# and the target cannot be opened. A structured error, never a crash.
	write_fixture_text(dir, "blocker", "not a directory")
	var target: String = dir.path_join("blocker").path_join("diagnostics.txt")
	var dumped: Dictionary = root.dump_diagnostics(target)
	expect_eq(String(dumped.get("disposition", "")), "error", "unwritable path is an error")
	var reason: String = String((dumped.get("error", {}) as Dictionary).get("reason", ""))
	expect_true(reason.contains("cannot open"), "reason is the named open failure")
	expect_false(FileAccess.file_exists(target), "nothing written")
	root.free()
	set_game_root(previous)
	remove_tree(dir)


func test_periodic_dump_cadence_is_fixed_tick() -> void:
	begin_test("periodic_dump_cadence_is_fixed_tick")
	var dir: String = create_temp_dir("diagnostics_interval")
	if dir.is_empty():
		return
	var previous: String = set_game_root("")
	var root := JCGameRoot.new()
	root.initialize()
	root.diagnostics_dump_enabled = true
	root.diagnostics_dump_path = dir.path_join("diag.txt")
	root.diagnostics_dump_interval = 5
	for _index: int in range(5):
		root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(root.diagnostics_dump_count, 1, "one dump at tick 5")
	for _index: int in range(4):
		root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(root.diagnostics_dump_count, 1, "no dump between cadence ticks")
	root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(root.diagnostics_dump_count, 2, "second dump at tick 10")
	root.diagnostics_dump_interval = 0
	for _index: int in range(10):
		root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(root.diagnostics_dump_count, 2, "interval 0 disables the periodic dump")
	root.free()
	set_game_root(previous)
	remove_tree(dir)
