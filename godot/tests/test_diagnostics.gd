extends "res://tests/test_case.gd"

## Tests for the W13.2 instrumentation exposure
## (docs/playability-plan.md W13.2): the JCGameBridge diagnostics block shape,
## the canonical counter/phase name sets, the narrow counter feed, the
## presentation-only wall timing separation and the A/B rule (instrumentation
## on vs off preserves the simulation canonical hash).
##
## The suite needs the native extension (ClassDB class JCGameBridge). When it
## is not loaded (a bare CI checkout), every test returns early: the
## pure-GDScript skeleton stays testable without the binary (run_tests.gd
## contract).

## The canonical counter names, in the C++ enum order
## (JCDiagnosticCounter in src/runtime/diagnostics.hpp).
const COUNTER_NAMES: Array[String] = [
	"archive_bytes_read", "package_cache_hits", "jobs", "meshes", "mesh_instances",
	"physics_bodies", "physics_islands", "physics_steps", "physics_sleeps",
	"physics_contact_pairs", "audio_voices", "audio_underruns", "movie_queue_drops",
	"mission_ticks", "checkpoint_bytes", "archive_reads", "package_cache_misses",
	"package_cache_bytes", "draws", "triangles",
]

## The canonical phase names, in the C++ enum order (JCDiagnosticPhase).
const PHASE_NAMES: Array[String] = [
	"input", "mission", "player", "agents", "vehicles", "projectiles",
	"physics", "apply", "animation", "checkpoint", "diagnostics", "snapshot",
]

## The fixed top-level keys of diagnostics_report() (insertion order).
const REPORT_KEYS: Array[String] = [
	"disposition", "enabled", "counters", "phase_ticks", "phase_wall_ms",
	"presentation_only", "physics_active_bodies", "mission_state_hash",
	"state_hash", "simulation_hash", "report", "presentation_report", "content",
	"error",
]

const CONTENT_KEYS: Array[String] = [
	"record_count", "arc_count", "cache_key", "lookups", "hits", "misses",
	"errors", "bytes",
]


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


## Moves a booted bridge to the Playing flow state without a mission.
func _to_playing(bridge: RefCounted) -> void:
	bridge.menu_action("boot_complete")
	bridge.menu_action("start_loading")
	bridge.menu_action("loading_complete")


func test_report_shape_before_boot() -> void:
	begin_test("test_report_shape_before_boot")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var report: Dictionary = bridge.diagnostics_report()
	for key: String in REPORT_KEYS:
		expect_true(report.has(key), "pre-boot report carries %s" % key)
	expect_eq(str(report.get("disposition", "")), "inactive", "no session yet")
	expect_eq(bool(report.get("enabled", true)), false, "no session: disabled shape")
	expect_eq((report.get("counters", {}) as Dictionary).size(), 0, "no counters yet")
	expect_eq((report.get("phase_ticks", {}) as Dictionary).size(), 0, "no phase ticks yet")
	expect_eq(int(report.get("state_hash", -1)), 0, "no diagnostics hash yet")
	expect_eq(int(report.get("simulation_hash", -1)), 0, "no simulation hash yet")
	var content: Dictionary = report.get("content", {})
	for key: String in CONTENT_KEYS:
		expect_true(content.has(key), "content block carries %s" % key)


func test_report_shape_and_counter_names() -> void:
	begin_test("test_report_shape_and_counter_names")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	_to_playing(bridge)
	for _index: int in range(3):
		expect_eq(str(bridge.step_input({}).get("disposition", "")), "ok", "step succeeds")
	var report: Dictionary = bridge.diagnostics_report()
	for key: String in REPORT_KEYS:
		expect_true(report.has(key), "report carries %s" % key)
	expect_eq(str(report.get("disposition", "")), "ok", "session report is ok")
	expect_eq(bool(report.get("presentation_only", false)), true,
		"phase_wall_ms is labelled presentation-only")
	var counters: Dictionary = report.get("counters", {})
	for name: String in COUNTER_NAMES:
		expect_true(counters.has(name), "counters carry %s" % name)
		expect_true(counters[name] is int, "counter %s is an int" % name)
	var phase_ticks: Dictionary = report.get("phase_ticks", {})
	var phase_wall: Dictionary = report.get("phase_wall_ms", {})
	for name: String in PHASE_NAMES:
		expect_true(phase_ticks.has(name), "phase_ticks carry %s" % name)
		expect_true(phase_wall.has(name), "phase_wall_ms carry %s" % name)
	expect_eq(int(phase_ticks.get("input", 0)), 3, "three input phase ticks")
	expect_eq(int(phase_ticks.get("snapshot", 0)), 3, "three snapshot phase ticks")
	expect_ne(int(report.get("state_hash", 0)), 0, "the diagnostics block hash is set")
	expect_eq(int(report.get("simulation_hash", 0)), bridge.state_hash(),
		"the simulation hash is reported separately")
	expect_eq(int(report.get("physics_active_bodies", -1)), 0, "no physics world attached")
	var content: Dictionary = report.get("content", {})
	for key: String in CONTENT_KEYS:
		expect_true(content.has(key), "content block carries %s" % key)


func test_note_feeds_counters_without_moving_the_simulation() -> void:
	begin_test("test_note_feeds_counters_without_moving_the_simulation")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	_to_playing(bridge)
	bridge.step_input({})
	var report: Dictionary = bridge.diagnostics_report()
	var simulation_before: int = int(report.get("simulation_hash", 0))
	var diagnostics_before: int = int(report.get("state_hash", 0))
	expect_true(bridge.diagnostics_note("movie_queue_drops", 2), "known counter accepted")
	expect_true(bridge.diagnostics_note("archive_reads", 5), "archive counter accepted")
	expect_false(bridge.diagnostics_note("not_a_counter", 1), "unknown counter rejected")
	expect_false(bridge.diagnostics_note("draws", -1), "negative delta rejected")
	report = bridge.diagnostics_report()
	var counters: Dictionary = report.get("counters", {})
	expect_eq(int(counters.get("movie_queue_drops", 0)), 2, "movie drops are fed")
	expect_eq(int(counters.get("archive_reads", 0)), 5, "archive reads are fed")
	expect_eq(int(report.get("simulation_hash", 0)), simulation_before,
		"instrumentation never moves the simulation hash")
	expect_ne(int(report.get("state_hash", 0)), diagnostics_before,
		"the diagnostics block hash moves")


func test_wall_time_is_presentation_only() -> void:
	begin_test("test_wall_time_is_presentation_only")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.boot("")
	_to_playing(bridge)
	bridge.step_input({})
	var report: Dictionary = bridge.diagnostics_report()
	var simulation_before: int = int(report.get("simulation_hash", 0))
	var diagnostics_before: int = int(report.get("state_hash", 0))
	expect_true(bridge.diagnostics_set_phase_wall_ms("physics", 12.5), "wall time accepted")
	expect_false(bridge.diagnostics_set_phase_wall_ms("no_phase", 1.0), "unknown phase rejected")
	expect_false(bridge.diagnostics_set_phase_wall_ms("physics", -1.0), "negative rejected")
	report = bridge.diagnostics_report()
	var wall: Dictionary = report.get("phase_wall_ms", {})
	expect_eq(float(wall.get("physics", 0.0)), 12.5, "the wall time is stored")
	expect_eq(int(report.get("simulation_hash", 0)), simulation_before,
		"wall time never moves the simulation hash")
	expect_eq(int(report.get("state_hash", 0)), diagnostics_before,
		"wall time never moves the diagnostics canonical hash")
	expect_true(str(report.get("presentation_report", "")).begins_with(
		"jc_diagnostics_presentation\npresentation_only=1\n"),
		"the presentation report is labelled")


func test_instrumentation_ab_preserves_simulation_hash() -> void:
	begin_test("test_instrumentation_ab_preserves_simulation_hash")
	var instrumented := _bridge_or_skip()
	var plain := _bridge_or_skip()
	if instrumented == null or plain == null:
		return
	instrumented.boot("")
	plain.boot("")
	_to_playing(instrumented)
	_to_playing(plain)
	expect_true(plain.diagnostics_set_enabled(false), "instrumentation disabled")
	expect_eq(bool(plain.diagnostics_report().get("enabled", true)), false, "the flag is off")
	for _index: int in range(10):
		var with: Dictionary = instrumented.step_input({})
		var without: Dictionary = plain.step_input({})
		expect_eq(str(with.get("disposition", "")), "ok", "instrumented step ok")
		expect_eq(str(without.get("disposition", "")), "ok", "plain step ok")
		expect_eq(int(without.get("snapshot", {}).get("state_hash", 0)),
			int(with.get("snapshot", {}).get("state_hash", 0)),
			"identical snapshot hashes at every tick")
	expect_eq(plain.state_hash(), instrumented.state_hash(),
		"A/B: the simulation canonical hash is identical")
	var plain_report: Dictionary = plain.diagnostics_report()
	var with_report: Dictionary = instrumented.diagnostics_report()
	expect_eq(int(plain_report.get("phase_ticks", {}).get("input", -1)), 0,
		"the plain run records no phase ticks")
	expect_eq(int(with_report.get("phase_ticks", {}).get("input", 0)), 10,
		"the instrumented run records one input tick per step")
	expect_ne(int(plain_report.get("state_hash", 0)), int(with_report.get("state_hash", 0)),
		"the instrumentation blocks differ")
