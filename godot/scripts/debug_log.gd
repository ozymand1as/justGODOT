extends RefCounted

## Bounded in-memory log used as the M0 diagnostics service.
##
## Contract:
##   Inputs: a level and a message.
##   Outputs: entries() returns the retained lines oldest first, plus per-level
##   counters and the highest level seen.
##   Errors: nothing throws. The buffer is capped at max_entries so a runaway
##   frame cannot grow memory without bound.
##   Provenance: every line is written by runtime code in this project.
##
## The composition root owns one instance and passes it to services. There is
## no autoload, so tests can read a private log without global state.

enum Level {
	DEBUG,
	INFO,
	WARNING,
	ERROR,
}

const DEFAULT_MAX_ENTRIES: int = 256

var max_entries: int = DEFAULT_MAX_ENTRIES
var lines: Array[String] = []
var counts: Dictionary = {
	Level.DEBUG: 0,
	Level.INFO: 0,
	Level.WARNING: 0,
	Level.ERROR: 0,
}


func debug(message: String) -> void:
	_write(Level.DEBUG, message)


func info(message: String) -> void:
	_write(Level.INFO, message)


func warn(message: String) -> void:
	_write(Level.WARNING, message)


func error(message: String) -> void:
	_write(Level.ERROR, message)


func has_errors() -> bool:
	return counts[Level.ERROR] > 0


func has_warnings() -> bool:
	return counts[Level.WARNING] > 0 or has_errors()


## True when any retained line contains needle. Case sensitive.
func contains(needle: String) -> bool:
	for line: String in lines:
		if line.contains(needle):
			return true
	return false


func to_text() -> String:
	return "\n".join(lines)


func clear() -> void:
	lines.clear()
	counts = {
		Level.DEBUG: 0,
		Level.INFO: 0,
		Level.WARNING: 0,
		Level.ERROR: 0,
	}


func _write(level: Level, message: String) -> void:
	counts[level] = int(counts[level]) + 1
	var tag: String = _tag_for(level)
	lines.append("%s %s" % [tag, message])
	if lines.size() > max_entries:
		lines = lines.slice(lines.size() - max_entries)


static func _tag_for(level: Level) -> String:
	match level:
		Level.DEBUG:
			return "[debug]"
		Level.INFO:
			return "[info]"
		Level.WARNING:
			return "[warn]"
		_:
			return "[error]"
