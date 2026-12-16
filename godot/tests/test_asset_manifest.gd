extends "res://tests/test_case.gd"

## Tests for JCAssetManifest (implementation plan 4.1 and M0).
## All fixtures are synthetic files in an OS temp directory and are removed
## before each test returns.


func test_empty_root_is_invalid() -> void:
	var manifest := JCAssetManifest.new()
	expect_false(manifest.validate(), "empty root must not validate")
	expect_eq(manifest.tab_entry, null, "no tab entry without a root")
	expect_eq(manifest.archive_entries.size(), 0, "no archive entries without a root")
	expect_eq(manifest.errors.size(), 1, "one structured error for empty root")
	if manifest.errors.size() == 1:
		expect_eq(manifest.errors[0].code, JCAssetManifest.ManifestError.Code.ROOT_MISSING, "error code")
	expect_eq(manifest.cache_key(), "", "no cache key before validation")


func test_missing_root_is_invalid() -> void:
	var manifest := JCAssetManifest.new()
	expect_false(manifest.validate_at("/nonexistent/just_godot_installation_%d" % Time.get_ticks_usec()), "missing root must not validate")
	expect_eq(manifest.errors.size(), 1, "one structured error for missing root")
	if manifest.errors.size() == 1:
		expect_eq(manifest.errors[0].code, JCAssetManifest.ManifestError.Code.ROOT_NOT_DIRECTORY, "error code")


func test_missing_tab_is_invalid() -> void:
	var dir: String = create_temp_dir("manifest_no_tab")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	var manifest := JCAssetManifest.new()
	expect_false(manifest.validate_at(dir), "root without pc.tab must not validate")
	expect_eq(manifest.errors.size(), 1, "one structured error for missing tab")
	if manifest.errors.size() == 1:
		expect_eq(manifest.errors[0].code, JCAssetManifest.ManifestError.Code.TAB_MISSING, "error code")
	expect_eq(manifest.archive_entries.size(), 0, "no archives collected when tab missing")
	expect_eq(manifest.cache_key(), "", "no cache key for invalid manifest")
	remove_tree(dir)


func test_missing_archives_is_invalid() -> void:
	var dir: String = create_temp_dir("manifest_no_arc")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.archive", "wrong suffix is ignored")
	var manifest := JCAssetManifest.new()
	expect_false(manifest.validate_at(dir), "root without pc*.arc must not validate")
	expect_eq(manifest.errors.size(), 1, "one structured error for missing archives")
	if manifest.errors.size() == 1:
		expect_eq(manifest.errors[0].code, JCAssetManifest.ManifestError.Code.ARCHIVE_MISSING, "error code")
	expect_eq(manifest.archive_entries.size(), 0, "non-matching file must not be collected")
	expect_eq(manifest.cache_key(), "", "no cache key for invalid manifest")
	remove_tree(dir)


func test_valid_synthetic_installation() -> void:
	var dir: String = create_temp_dir("manifest_valid")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1 synthetic table bytes")
	write_fixture_text(dir, "pc01.arc", "ARCHIVE-ONE")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	write_fixture_text(dir, "readme.txt", "not an archive")

	var manifest := JCAssetManifest.new()
	expect_true(manifest.validate_at(dir), "synthetic installation must validate")
	expect_eq(manifest.errors.size(), 0, "no errors on valid installation")
	expect_true(manifest.validated, "validated flag set")
	if manifest.tab_entry != null:
		expect_eq(manifest.tab_entry.path, dir.path_join("pc.tab"), "tab path recorded")
		expect_eq(manifest.tab_entry.size_bytes, "TABv1 synthetic table bytes".length(), "tab size recorded")
		expect_eq(
			manifest.tab_entry.content_hash,
			JCAssetManifest.hash_bytes("TABv1 synthetic table bytes".to_utf8_buffer()),
			"tab content hash equals SHA-256 of bytes"
		)
	else:
		fail("tab_entry missing on valid installation")

	expect_eq(manifest.archive_entries.size(), 2, "only pc*.arc files collected")
	if manifest.archive_entries.size() == 2:
		expect_eq(manifest.archive_entries[0].path.get_file(), "pc00.arc", "archives sorted by name")
		expect_eq(manifest.archive_entries[1].path.get_file(), "pc01.arc", "archives sorted by name")
		expect_eq(manifest.archive_entries[0].size_bytes, "ARCHIVE-ZERO".length(), "archive size recorded")
		expect_eq(manifest.archive_entries[0].content_hash, "", "archive hash is documented M0 placeholder")

	var key_before: String = manifest.cache_key()
	expect_not_empty(key_before, "cache key on valid manifest")
	expect_not_empty(manifest.describe(), "describe returns a summary")
	expect_true(manifest.validate(), "re-validate succeeds")
	expect_eq(manifest.cache_key(), key_before, "cache key is stable across reloads")
	expect_eq(manifest.cache_key().length(), 64, "cache key is a SHA-256 hex digest")

	remove_tree(dir)


func test_archive_change_changes_cache_key() -> void:
	var dir: String = create_temp_dir("manifest_key_change")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	var manifest := JCAssetManifest.new()
	expect_true(manifest.validate_at(dir), "first validation")
	var key_one: String = manifest.cache_key()
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO-WITH-MORE-BYTES")
	expect_true(manifest.validate(), "second validation")
	var key_two: String = manifest.cache_key()
	expect_ne(key_one, key_two, "cache key must change when archive input changes")
	remove_tree(dir)


func test_environment_root_injection() -> void:
	var dir: String = create_temp_dir("manifest_env")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	var previous: String = set_game_root(dir)

	expect_eq(JCAssetManifest.game_root_from_environment(), dir, "environment variable readable")
	var manifest := JCAssetManifest.new()
	manifest.root_path = JCAssetManifest.game_root_from_environment()
	expect_true(manifest.validate(), "manifest validates from JC_GAME_ROOT")
	expect_not_empty(manifest.cache_key(), "cache key available from environment root")

	set_game_root(previous)
	remove_tree(dir)


func test_never_writes_to_installation() -> void:
	var dir: String = create_temp_dir("manifest_readonly")
	if dir.is_empty():
		return
	write_fixture_text(dir, "pc.tab", "TABv1")
	write_fixture_text(dir, "pc00.arc", "ARCHIVE-ZERO")
	write_fixture_text(dir, "pc01.arc", "ARCHIVE-ONE")
	var names_before: Array[String] = list_file_names(dir)
	var snapshot_before: Dictionary = snapshot_files(dir)

	var manifest := JCAssetManifest.new()
	expect_true(manifest.validate_at(dir), "validation succeeds")
	expect_not_empty(manifest.cache_key(), "cache key computed")
	expect_not_empty(manifest.describe(), "summary computed")
	expect_true(manifest.validate(), "second validation succeeds")

	expect_eq(list_file_names(dir), names_before, "manifest must not create or remove files")
	expect_eq(snapshot_files(dir), snapshot_before, "manifest must not modify file sizes")
	remove_tree(dir)


func test_write_guard_detects_inside_paths() -> void:
	var dir: String = create_temp_dir("manifest_guard")
	if dir.is_empty():
		return
	var manifest := JCAssetManifest.new()
	manifest.root_path = dir
	expect_true(manifest.is_inside_installation(dir), "root itself is inside installation")
	expect_true(manifest.is_inside_installation(dir.path_join("pc.tab")), "file under root is inside installation")
	expect_true(manifest.is_inside_installation(dir.path_join("build/import/out.res")), "nested path is inside installation")
	expect_false(manifest.is_inside_installation(dir.get_base_dir().path_join("outside.txt")), "sibling path is outside")
	expect_false(manifest.is_inside_installation(""), "empty path is refused")
	expect_false(JCAssetManifest.new().is_inside_installation(dir), "no root means nothing is inside")
	remove_tree(dir)


func test_hash_file_matches_hash_bytes() -> void:
	var dir: String = create_temp_dir("manifest_hash")
	if dir.is_empty():
		return
	var payload: String = "justGODOT synthetic hash payload 0123456789"
	var path: String = write_fixture_text(dir, "fixture.bin", payload)
	expect_eq(JCAssetManifest.hash_file(path), JCAssetManifest.hash_bytes(payload.to_utf8_buffer()), "streaming and in-memory hashes agree")
	expect_eq(JCAssetManifest.hash_file(path.path_join("missing")), "", "missing file hashes to empty string")
	remove_tree(dir)
