extends "res://tests/test_case.gd"

## Tests for the W1.3 terrain path of the native JCGameBridge
## (docs/playability-plan.md W1.3): load_terrain_global()/load_terrain_for_rect()
## API shape, the rect input validation (which precedes the content gate) and
## the structured no-content error. Headless-feasible WITHOUT an installation:
## every success-path assertion is skip-guarded (the suite never requires
## JC_GAME_ROOT — the corpus gates live in tests/cpp/test_world_terrain.cpp).
##
## The suite needs the native extension (ClassDB class JCGameBridge). When it
## is not loaded (a bare CI checkout), every test returns early: the
## pure-GDScript skeleton stays testable without the binary (run_tests.gd
## contract).

func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func test_terrain_methods_exist() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return # extension not loaded; nothing to test
	expect_true(bridge.has_method("load_terrain_global"), "JCGameBridge exposes load_terrain_global")
	expect_true(
		bridge.has_method("load_terrain_for_rect"), "JCGameBridge exposes load_terrain_for_rect"
	)


func test_load_terrain_without_content_is_structured_error() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var boot: Dictionary = bridge.boot("")
	expect_eq(boot.get("disposition", ""), "ok", "boot succeeds without an install root")
	expect_eq(bridge.content_ready(), false, "an empty root opens no content service")
	var result: Dictionary = bridge.load_terrain_global()
	expect_eq(result.get("disposition", ""), "error", "terrain without content is a structured error")
	var error: Dictionary = result.get("error", {})
	expect_not_empty(str(error.get("reason", "")), "the error names the missing content service")
	expect_true(
		str(error.get("reason", "")).contains("content"),
		"the error reason mentions the content service"
	)
	expect_eq(result.get("mesh"), null, "no mesh without content")
	expect_eq(result.get("plan"), {}, "no plan without content")
	var terrain: Dictionary = result.get("terrain", {})
	expect_eq(terrain.get("attached", true), false, "nothing attached without content")
	expect_eq(terrain.get("body", 0), -1, "no terrain body without content")
	expect_eq(result.get("flow", ""), "boot", "the flow is unchanged by a rejected load")


func test_load_terrain_rect_validation_precedes_content() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var boot: Dictionary = bridge.boot("")
	expect_eq(boot.get("disposition", ""), "ok", "boot succeeds without an install root")

	# Out-of-range component (negative): invalid_argument before the content gate.
	var negative: Dictionary = bridge.load_terrain_for_rect(-1, 0, 10, 10)
	expect_eq(negative.get("disposition", ""), "error", "a negative rect component is rejected")
	expect_eq(
		str(negative.get("error", {}).get("code", "")), "invalid_argument",
		"the rect rejection is invalid_argument"
	)

	# Oversized component (512 > 511): same gate.
	var oversized: Dictionary = bridge.load_terrain_for_rect(0, 0, 512, 10)
	expect_eq(oversized.get("disposition", ""), "error", "an oversized rect component is rejected")

	# Inverted rect: rejected, never swapped (explicit caller input).
	var inverted: Dictionary = bridge.load_terrain_for_rect(10, 0, 5, 10)
	expect_eq(inverted.get("disposition", ""), "error", "an inverted rect is rejected")

	# A VALID rect (the A1M1 reference rect from the W1.2 corpus pin) passes
	# the input gate and reaches the content gate — the error is the missing
	# content service, not the rect.
	var valid: Dictionary = bridge.load_terrain_for_rect(443, 20, 487, 44)
	expect_eq(valid.get("disposition", ""), "error", "a valid rect without content is still an error")
	expect_true(
		str(valid.get("error", {}).get("reason", "")).contains("content"),
		"the valid rect reaches the content gate"
	)
