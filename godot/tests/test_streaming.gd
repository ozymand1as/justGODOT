extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W1.5 chunk-streaming wiring (docs/playability-plan.md W1.5):
## the JCStreamingBridge adapter's API shape, the observer queue drain, the
## stats exposure, the JCGameBridge start/stop gates and the no-mission
## inertness of JCGameRoot. Synthetic/skip-guarded only — no install root, no
## corpus, no wall clock. The success-path node building (terrain quads,
## instance batches) needs an installation; the corpus gates live in
## tests/cpp/test_streaming_wiring.cpp (A1M1) and the extension smoke test.
##
## The suite needs the native extension (ClassDB classes). When it is not
## loaded (a bare CI checkout), every test returns early: the pure-GDScript
## skeleton stays testable without the binary (run_tests.gd contract).


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func _streaming_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCStreamingBridge"):
		return null
	return ClassDB.instantiate("JCStreamingBridge") as RefCounted


func test_classes_are_registered() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return # extension not loaded; nothing to test
	expect_true(ClassDB.class_exists("JCStreamingBridge"), "JCStreamingBridge is registered in ClassDB")


func test_streaming_api_shape() -> void:
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCStreamingBridge"):
		return
	for method: String in ["start_streaming", "stop_streaming", "streaming_bridge"]:
		expect_true(
			ClassDB.class_has_method("JCGameBridge", method),
			"JCGameBridge exposes %s" % method
		)
	for method: String in ["drain_pending", "push_observer_event", "set_player_cell", "stats"]:
		expect_true(
			ClassDB.class_has_method("JCStreamingBridge", method),
			"JCStreamingBridge exposes %s" % method
		)


func test_stats_shape_before_setup() -> void:
	var streaming := _streaming_or_skip()
	if streaming == null:
		return
	var stats: Dictionary = streaming.stats()
	expect_eq(stats.get("active", true), false, "an unconfigured bridge is inactive")
	expect_eq(stats.get("pending", 1), 0, "the pending queue starts empty")
	expect_eq(stats.get("live", 1), 0, "no live chunks before setup")
	expect_eq(stats.get("attached_total", 1), 0, "no observer events before setup")
	expect_eq(stats.get("detached_total", 1), 0, "no observer events before setup")
	expect_eq(stats.get("drained", 1), 0, "nothing drained before setup")
	expect_eq(stats.get("nodes_built", 1), 0, "no nodes built before setup")
	expect_eq(stats.get("nodes_skipped", 1), 0, "no nodes skipped before setup")
	expect_eq(stats.get("nodes_freed", 1), 0, "no nodes freed before setup")
	expect_eq(stats.get("streamer_live", 1), 0, "no streamer live before setup")
	expect_eq(stats.get("streamer_tick", 1), 0, "no streamer tick before setup")
	expect_eq(stats.get("has_player_cell", true), false, "no player cell before the first feed")
	var config: Dictionary = stats.get("config", {})
	expect_true(config.has("load_radius"), "the config reports load_radius")
	expect_true(config.has("max_live_chunks"), "the config reports max_live_chunks")
	expect_true(config.has("budget_attaches_per_tick"), "the config reports the attach budget")


func test_drain_empty_queue_is_ok() -> void:
	var streaming := _streaming_or_skip()
	if streaming == null:
		return
	var first: Dictionary = streaming.drain_pending()
	expect_eq(first.get("disposition", ""), "ok", "draining an empty queue is ok")
	expect_eq(first.get("drained", 1), 0, "an empty queue drains nothing")
	expect_eq(first.get("pending", 1), 0, "the queue stays empty")
	var second: Dictionary = streaming.drain_pending()
	expect_eq(second.get("disposition", ""), "ok", "repeated drains stay ok")
	expect_eq(second.get("drained", 1), 0, "repeated drains still drain nothing")


func test_observer_queue_drains() -> void:
	var streaming := _streaming_or_skip()
	if streaming == null:
		return
	# A terrain attach with no content service: the chunk cannot resolve, so
	# the drain records a labelled skip (never fabricated content).
	var terrain_push: Dictionary = streaming.push_observer_event(0, 0, true, true, 1)
	expect_eq(terrain_push.get("disposition", ""), "ok", "the observer event queues")
	expect_eq(terrain_push.get("queued", 0), 1, "one event is queued")
	expect_eq(streaming.stats().get("pending", 0), 1, "the pending queue holds the event")
	var terrain_drain: Dictionary = streaming.drain_pending()
	expect_eq(terrain_drain.get("disposition", ""), "ok", "the drain is ok")
	expect_eq(terrain_drain.get("drained", 0), 1, "the terrain attach drains")
	expect_eq(terrain_drain.get("pending", 1), 0, "the queue empties")
	expect_eq(streaming.stats().get("nodes_skipped", 0), 1, "the unresolvable terrain chunk is a labelled skip")
	expect_eq(streaming.stats().get("nodes_built", 1), 0, "nothing is fabricated without content")

	# An instances attach: production has no per-cell source, so the drain
	# records a labelled skip as well.
	streaming.push_observer_event(0, 0, false, true, 2)
	var instances_drain: Dictionary = streaming.drain_pending()
	expect_eq(instances_drain.get("drained", 0), 1, "the instances attach drains")
	expect_eq(streaming.stats().get("nodes_skipped", 0), 2, "the instances chunk is a labelled skip")

	# A detach with nothing live: a no-op (the queue still drains).
	streaming.push_observer_event(0, 0, true, false, 3)
	var detach_drain: Dictionary = streaming.drain_pending()
	expect_eq(detach_drain.get("drained", 0), 1, "the detach drains")
	expect_eq(streaming.stats().get("nodes_freed", 1), 0, "nothing was live to free")
	expect_eq(streaming.stats().get("pending", 1), 0, "the queue is empty after the drains")
	expect_eq(streaming.stats().get("drained", 0), 3, "three events drained in total")


func test_set_player_cell_marks_stats() -> void:
	var streaming := _streaming_or_skip()
	if streaming == null:
		return
	streaming.set_player_cell(100.0, 200.0)
	expect_eq(streaming.stats().get("has_player_cell", false), true, "the player cell is recorded")
	# A second feed (the LOD band input; the drain is unaffected).
	streaming.set_player_cell(-64.0, 0.0)
	expect_eq(streaming.stats().get("has_player_cell", true), true, "the player cell stays recorded")


func test_start_streaming_gates() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# Without boot: a structured error (the session does not exist).
	var no_boot: Dictionary = bridge.start_streaming(null)
	expect_eq(no_boot.get("disposition", ""), "error", "start_streaming without boot is an error")
	# Booted without an installation: a structured skip (streaming needs the
	# terrain chunk record; never fabricated) and no bridge object.
	var boot: Dictionary = bridge.boot("")
	expect_eq(boot.get("disposition", ""), "ok", "boot succeeds without an install root")
	expect_eq(bridge.content_ready(), false, "an empty root opens no content service")
	var skipped: Dictionary = bridge.start_streaming(null)
	expect_eq(skipped.get("disposition", ""), "skipped", "start_streaming without content is a skip")
	expect_eq(skipped.get("bridge"), null, "no bridge object without content")
	expect_eq(bridge.streaming_bridge(), null, "the game bridge holds no streaming stack")
	# stop_streaming without a stack: an ok no-op.
	var stopped: Dictionary = bridge.stop_streaming()
	expect_eq(stopped.get("disposition", ""), "ok", "stop_streaming without a stack is ok")
	expect_eq(stopped.get("was_active", true), false, "nothing was active")


func test_game_root_streaming_inert_without_mission() -> void:
	# No-mission runs never attach the streaming stack: build_mission_world()
	# without a registered mission fails (or skips) and the root keeps no
	# streaming bridge; step_once() and streaming_stats() stay inert.
	var previous: String = set_game_root("")
	var game_root := JCGameRoot.new()
	game_root.initialize()
	expect_true(game_root.initialized, "game root initialized without installation")
	expect_eq(game_root.streaming_bridge, null, "no streaming bridge before a mission world")
	expect_eq(game_root.streaming_stats(), {}, "no streaming stats before a mission world")
	var world: Dictionary = game_root.build_mission_world("does_not_exist")
	expect_true(
		world.get("disposition", "") in ["error", "skipped"],
		"build_mission_world without a registered mission fails or skips"
	)
	expect_eq(game_root.streaming_bridge, null, "a failed mission world attaches no streaming stack")
	for _index: int in range(3):
		game_root.step_once(JCGameRoot.FIXED_DT)
	expect_eq(game_root.streaming_bridge, null, "stepping without a mission world stays inert")
	expect_eq(game_root.streaming_stats(), {}, "no streaming stats without a mission world")
	game_root.free()
	set_game_root(previous)
