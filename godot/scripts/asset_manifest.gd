extends RefCounted

## Installation manifest for an original game installation.
##
## Contract:
##   Inputs: an installation root directory, a table file name and an archive
##   glob. The root may come from the caller or from the JC_GAME_ROOT
##   environment variable.
##   Outputs: validate() collects one Entry per pc.tab and pc*.arc file with
##   path, size and content hash, plus a deterministic cache_key().
##   Errors: validate() returns false and appends ManifestError records with a
##   code, the offending source path and a reason. Nothing is guessed.
##   Provenance: every entry is read straight from the installation on disk.
##
## This class never writes to the installation. It opens files read-only and
## has no create/write/delete path. Callers that receive an output path should
## ask is_inside_installation() before writing, so imported data can never land
## in the original installation.

## Version of the decoded asset schema this manifest describes. Bump when an
## importer changes the meaning of cached data.
const SCHEMA_VERSION: int = 1
const DEFAULT_TAB_FILE: String = "pc.tab"
const DEFAULT_ARCHIVE_GLOB: String = "pc*.arc"
const ENV_GAME_ROOT: String = "JC_GAME_ROOT"
const CACHE_KEY_ALGORITHM: String = "sha256"


class ManifestError:
	extends RefCounted

	enum Code {
		ROOT_MISSING,
		ROOT_NOT_DIRECTORY,
		TAB_MISSING,
		TAB_UNREADABLE,
		ARCHIVE_MISSING,
		ARCHIVE_UNREADABLE,
	}

	var code: Code
	var source: String
	var reason: String

	func _init(p_code: Code = Code.ROOT_MISSING, p_source: String = "", p_reason: String = "") -> void:
		code = p_code
		source = p_source
		reason = p_reason

	func to_text() -> String:
		return "%s: %s" % [source, reason]


class Entry:
	extends RefCounted

	var path: String
	var size_bytes: int
	var content_hash: String

	func _init(p_path: String = "", p_size_bytes: int = 0, p_content_hash: String = "") -> void:
		path = p_path
		size_bytes = p_size_bytes
		content_hash = p_content_hash

	func to_text() -> String:
		return "%s (%d bytes, %s)" % [path, size_bytes, content_hash]


var root_path: String = ""
var tab_file_name: String = DEFAULT_TAB_FILE
var archive_glob: String = DEFAULT_ARCHIVE_GLOB
var schema_version: int = SCHEMA_VERSION

var tab_entry: Entry = null
var archive_entries: Array[Entry] = []
var errors: Array[ManifestError] = []
var validated: bool = false


## Returns JC_GAME_ROOT as configured for this process. Empty string means the
## caller has not selected an installation, which is the normal CI state.
static func game_root_from_environment() -> String:
	return OS.get_environment(ENV_GAME_ROOT)


## Sets root_path and validates. Passing an empty root keeps root_path and lets
## validate() report ROOT_MISSING. Returns validate().
func validate_at(root: String) -> bool:
	if not root.is_empty():
		root_path = root
	return validate()


## Reads the installation and fills tab_entry and archive_entries. Read-only.
## Returns true only when the root is a directory, pc.tab is readable and at
## least one pc*.arc is readable.
func validate() -> bool:
	errors.clear()
	tab_entry = null
	archive_entries.clear()
	validated = false

	if root_path.is_empty():
		_add_error(ManifestError.Code.ROOT_MISSING, "", "%s is not set and no root path was supplied" % ENV_GAME_ROOT)
		return false
	if not DirAccess.dir_exists_absolute(root_path):
		_add_error(ManifestError.Code.ROOT_NOT_DIRECTORY, root_path, "installation root is not a directory")
		return false

	var tab_path: String = root_path.path_join(tab_file_name)
	if not FileAccess.file_exists(tab_path):
		_add_error(ManifestError.Code.TAB_MISSING, tab_path, "table file is missing")
		return false
	var tab_size: int = _file_size(tab_path)
	var tab_bytes: PackedByteArray = _read_all_bytes(tab_path)
	if tab_size < 0 or tab_bytes.size() != tab_size:
		_add_error(ManifestError.Code.TAB_UNREADABLE, tab_path, "table file could not be read")
		return false
	tab_entry = Entry.new(tab_path, tab_bytes.size(), hash_bytes(tab_bytes))

	for archive_path: String in _list_archives():
		var archive_size: int = _file_size(archive_path)
		if archive_size < 0:
			_add_error(ManifestError.Code.ARCHIVE_UNREADABLE, archive_path, "archive file could not be read")
			continue
		# Placeholder: archive content hashing is not implemented in M0. Archive
		# identity is its ordered name and byte size until the ARC reader lands.
		archive_entries.append(Entry.new(archive_path, archive_size, ""))

	if archive_entries.is_empty():
		_add_error(ManifestError.Code.ARCHIVE_MISSING, root_path, "no file matches %s" % archive_glob)

	validated = errors.is_empty()
	return validated


## Deterministic cache identity per implementation plan section 4.1:
##   hash(pc.tab bytes + ordered pc*.arc sizes/hashes + schema + Godot version)
## Placeholder: pc.tab contributes its full content hash, archives contribute
## their ordered name and byte size only. Returns "" until validate() succeeds.
func cache_key() -> String:
	if not validated:
		return ""
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	_feed(ctx, CACHE_KEY_ALGORITHM.to_utf8_buffer())
	_feed(ctx, ("%d" % schema_version).to_utf8_buffer())
	_feed(ctx, String(Engine.get_version_info().get("string", "unknown")).to_utf8_buffer())
	if tab_entry != null:
		_feed(ctx, tab_entry.path.get_file().to_utf8_buffer())
		_feed(ctx, tab_entry.content_hash.to_utf8_buffer())
		_feed(ctx, ("%d" % tab_entry.size_bytes).to_utf8_buffer())
	for entry: Entry in archive_entries:
		_feed(ctx, entry.path.get_file().to_utf8_buffer())
		_feed(ctx, ("%d" % entry.size_bytes).to_utf8_buffer())
		_feed(ctx, entry.content_hash.to_utf8_buffer())
	return ctx.finish().hex_encode()


## True when path resolves inside the installation root. Callers must use this
## to refuse writes into an original installation.
func is_inside_installation(path: String) -> bool:
	if root_path.is_empty() or path.is_empty():
		return false
	var root_abs: String = root_path.simplify_path().trim_suffix("/")
	var target_abs: String = path.simplify_path()
	if root_abs.is_empty():
		return false
	return target_abs == root_abs or target_abs.begins_with(root_abs + "/")


## One-line summary for logs. Safe to call before validate().
func describe() -> String:
	if not validated:
		var first_error: String = ""
		if not errors.is_empty():
			first_error = errors[0].to_text()
		return "installation invalid (%s)" % first_error
	return "%d archive(s), schema %d, cache_key %s" % [archive_entries.size(), schema_version, cache_key()]


## Streaming SHA-256 of a file, read in bounded chunks. Returns "" on failure.
static func hash_file(path: String) -> String:
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return ""
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	while not file.eof_reached():
		var chunk: PackedByteArray = file.get_buffer(1 << 16)
		if chunk.is_empty():
			break
		_feed(ctx, chunk)
	file.close()
	return ctx.finish().hex_encode()


## SHA-256 of an in-memory buffer. Used for pc.tab, which is small.
static func hash_bytes(bytes: PackedByteArray) -> String:
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	_feed(ctx, bytes)
	return ctx.finish().hex_encode()


## HashingContext.update() rejects empty buffers, so skip them explicitly.
static func _feed(ctx: HashingContext, bytes: PackedByteArray) -> void:
	if not bytes.is_empty():
		ctx.update(bytes)


func _list_archives() -> Array[String]:
	var found: Array[String] = []
	var dir := DirAccess.open(root_path)
	if dir == null:
		return found
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if not dir.current_is_dir() and name.match(archive_glob):
			found.append(root_path.path_join(name))
		name = dir.get_next()
	dir.list_dir_end()
	# Sorted so cache_key() and entry order never depend on directory order.
	found.sort()
	return found


func _read_all_bytes(path: String) -> PackedByteArray:
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return PackedByteArray()
	var bytes: PackedByteArray = file.get_buffer(file.get_length())
	file.close()
	return bytes


func _file_size(path: String) -> int:
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return -1
	var size: int = file.get_length()
	file.close()
	return size


func _add_error(code: ManifestError.Code, source: String, reason: String) -> void:
	errors.append(ManifestError.new(code, source, reason))
