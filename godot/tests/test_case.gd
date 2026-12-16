extends RefCounted

const JCAssetManifest = preload("res://scripts/asset_manifest.gd")

## Base class for headless GDScript test suites.
##
## Contract:
##   Inputs: a suite subclass declares methods named test_*() that take no
##   arguments.
##   Outputs: failures() holds one text line per failed expectation, prefixed
##   with the running test name. run_tests.gd prints and counts them.
##   Errors: an expectation never throws, so one broken case cannot hide the
##   rest of the suite.
##   Provenance: helpers here create only temporary synthetic fixtures under the
##   OS temp directory and always remove them.

var failures: Array[String] = []
var current_test: String = ""
var scene_tree: SceneTree = null
var _temp_counter: int = 0


func begin_test(name: String) -> void:
	current_test = name


func fail(message: String) -> void:
	failures.append("%s: %s" % [current_test, message])


func expect_true(condition: bool, message: String) -> void:
	if not condition:
		fail("expected true, got false: %s" % message)


func expect_false(condition: bool, message: String) -> void:
	if condition:
		fail("expected false, got true: %s" % message)


func expect_eq(actual: Variant, expected: Variant, message: String) -> void:
	if actual != expected:
		fail("%s (actual %s, expected %s)" % [message, str(actual), str(expected)])


func expect_ne(actual: Variant, unexpected: Variant, message: String) -> void:
	if actual == unexpected:
		fail("%s (both %s)" % [message, str(actual)])


func expect_not_empty(value: String, message: String) -> void:
	if value.is_empty():
		fail("expected non-empty string: %s" % message)


## Creates a unique empty directory under the OS temp directory.
func create_temp_dir(prefix: String) -> String:
	_temp_counter += 1
	var base: String = OS.get_temp_dir().path_join("just_godot_tests")
	DirAccess.make_dir_recursive_absolute(base)
	var path: String = base.path_join("%s_%d_%d" % [prefix, Time.get_ticks_usec(), _temp_counter])
	var err: Error = DirAccess.make_dir_recursive_absolute(path)
	if err != OK:
		fail("could not create temp dir %s (%s)" % [path, error_string(err)])
		return ""
	return path


## Writes a synthetic fixture file. Returns the absolute path, or "" on error.
func write_fixture_file(dir_path: String, file_name: String, bytes: PackedByteArray) -> String:
	var path: String = dir_path.path_join(file_name)
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		fail("could not write fixture %s (%s)" % [path, error_string(FileAccess.get_open_error())])
		return ""
	file.store_buffer(bytes)
	file.close()
	return path


func write_fixture_text(dir_path: String, file_name: String, text: String) -> String:
	return write_fixture_file(dir_path, file_name, text.to_utf8_buffer())


## Removes a directory and everything under it. Missing paths are ignored.
static func remove_tree(path: String) -> void:
	if path.is_empty():
		return
	var dir := DirAccess.open(path)
	if dir == null:
		return
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		var child: String = path.path_join(name)
		if dir.current_is_dir():
			remove_tree(child)
		else:
			DirAccess.remove_absolute(child)
		name = dir.get_next()
	dir.list_dir_end()
	DirAccess.remove_absolute(path)


## Lists file names directly under path, sorted, for "must not write" checks.
static func list_file_names(path: String) -> Array[String]:
	var names: Array[String] = []
	var dir := DirAccess.open(path)
	if dir == null:
		return names
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if not dir.current_is_dir():
			names.append(name)
		name = dir.get_next()
	dir.list_dir_end()
	names.sort()
	return names


## Records file name to size for every file directly under path.
static func snapshot_files(path: String) -> Dictionary:
	var snapshot: Dictionary = {}
	var dir := DirAccess.open(path)
	if dir == null:
		return snapshot
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if not dir.current_is_dir():
			var file := FileAccess.open(path.path_join(name), FileAccess.READ)
			if file != null:
				snapshot[name] = file.get_length()
				file.close()
		name = dir.get_next()
	dir.list_dir_end()
	return snapshot


## Sets JC_GAME_ROOT for one test and returns the previous value so the caller
## can restore it. Empty string unsets the variable.
static func set_game_root(value: String) -> String:
	var previous: String = OS.get_environment(JCAssetManifest.ENV_GAME_ROOT)
	OS.set_environment(JCAssetManifest.ENV_GAME_ROOT, value)
	return previous
