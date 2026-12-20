extends "res://tests/test_case.gd"

## Tests for the native JCGameContent (playability plan W1.1): the archive
## content service's script-facing surface — registration, the no-root error
## path, closed-state grace and the game bridge's content wiring. Headless
## and install-free: JC_GAME_ROOT is NOT required to run the suite (the
## tests guard on it where the JC_GAME_ROOT fallback would change the
## outcome). Synthetic only — no corpus, no wall clock.
##
## The suite needs the native extension (ClassDB classes JCGameContent and
## JCGameBridge). When they are not loaded (a bare CI checkout), every test
## returns early: the pure-GDScript skeleton stays testable without the
## binary (run_tests.gd contract).

const CONTENT_CLASS := "JCGameContent"
const BOGUS_ROOT := "/definitely/not/an/install/root"


func _content_or_skip() -> RefCounted:
	if not ClassDB.class_exists(CONTENT_CLASS):
		return null
	return ClassDB.instantiate(CONTENT_CLASS) as RefCounted


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func test_class_is_registered() -> void:
	if not ClassDB.class_exists(CONTENT_CLASS):
		return # extension not loaded; nothing to test
	expect_true(true, "JCGameContent is registered in ClassDB")


func test_open_without_root_is_rejected() -> void:
	var content := _content_or_skip()
	if content == null:
		return
	if OS.get_environment("JC_GAME_ROOT") != "":
		return # the JC_GAME_ROOT fallback would open; the error path is not testable
	var result: Dictionary = content.open("")
	expect_eq(result.get("disposition", ""), "error", "open without a root is rejected")
	expect_eq((result.get("error", {}) as Dictionary).get("code", ""), "invalid_argument",
			"the no-root rejection is invalid_argument")
	expect_eq(content.ready(), false, "a rejected open leaves the service closed")
	# A bogus root is a structured rejection too (never a crash, never a write).
	var bogus: Dictionary = content.open(BOGUS_ROOT)
	expect_eq(bogus.get("disposition", ""), "error", "opening a bogus root is rejected")
	expect_eq(content.ready(), false, "a failed open leaves the service closed")


func test_api_shape() -> void:
	var content := _content_or_skip()
	if content == null:
		return
	for method: String in ["open", "resolve", "has", "resolve_blo", "resolve_lod",
			"resolve_rbm", "resolve_dds", "resolve_bin", "resolve_fsm", "resolve_bfsm",
			"resolve_ai_graph", "ready", "cache_key", "archive_info"]:
		expect_true(content.has_method(method), "JCGameContent has %s" % method)


func test_closed_state_is_graceful() -> void:
	var content := _content_or_skip()
	if content == null:
		return
	# The closed state never crashes and never fabricates content.
	expect_eq(content.ready(), false, "a fresh service is not ready")
	expect_eq(content.resolve("anything").size(), 0, "resolve without open is empty")
	expect_eq(content.has("anything"), false, "has without open is false")
	expect_eq(content.cache_key(), "", "cache_key without open is empty")
	var info: Dictionary = content.archive_info()
	expect_eq(info.get("ready", true), false, "archive_info reports not ready")
	expect_eq(info.get("record_count", -1), 0, "archive_info record_count is zero")
	expect_eq(info.get("arc_count", -1), 0, "archive_info arc_count is zero")
	expect_eq(info.get("cache_key", "x"), "", "archive_info cache_key is empty")
	# The typed lookups report the not-open state as a structured error.
	for method: String in ["resolve_blo", "resolve_lod", "resolve_rbm", "resolve_dds", "resolve_bin",
			"resolve_fsm", "resolve_bfsm", "resolve_ai_graph"]:
		var typed: Dictionary = content.callv(method, ["x"])
		expect_eq(typed.get("disposition", ""), "error", "%s without open is an error" % method)
		expect_eq((typed.get("error", {}) as Dictionary).get("code", ""), "unsupported",
				"%s not-open code is unsupported" % method)


func test_bridge_content_surface() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	for method: String in ["content_open", "content_ready", "content_resolve",
			"content_has", "content_cache_key", "content_info"]:
		expect_true(bridge.has_method(method), "JCGameBridge has %s" % method)
	# content_open before boot is a structured rejection.
	var fresh := _bridge_or_skip()
	if fresh != null:
		var rejected: Dictionary = fresh.content_open(BOGUS_ROOT)
		expect_eq(rejected.get("disposition", ""), "error", "content_open before boot is rejected")
	# boot("") keeps the boot-without-installation contract: no content.
	var boot_result: Dictionary = bridge.boot("")
	expect_eq(boot_result.get("disposition", ""), "ok", "boot without a root succeeds")
	expect_eq((boot_result.get("content", {}) as Dictionary).get("disposition", ""), "skipped",
			"boot without a root skips the content service")
	expect_eq(bridge.content_ready(), false, "boot without a root leaves no content")
	expect_eq(bridge.content_cache_key(), "", "no cache key without content")
	expect_eq(bridge.content_resolve("x").size(), 0, "content_resolve without content is empty")
	expect_eq(bridge.content_has("x"), false, "content_has without content is false")
	var info: Dictionary = bridge.content_info()
	expect_eq(info.get("ready", true), false, "content_info reports not ready")
	# A bogus root is a structured rejection on the booted bridge too (the
	# explicit root never falls back, so this holds with JC_GAME_ROOT set).
	var bogus: Dictionary = bridge.content_open(BOGUS_ROOT)
	expect_eq(bogus.get("disposition", ""), "error", "content_open with a bogus root is rejected")
	expect_eq(bridge.content_ready(), false, "a failed content_open leaves no content")
