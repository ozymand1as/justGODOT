extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the main scene and project-wide composition settings
## (implementation plan M0 acceptance: the project opens and runs empty).


func test_project_settings() -> void:
	expect_eq(String(ProjectSettings.get_setting("application/run/main_scene", "")), "res://scenes/main.tscn", "main scene path")
	expect_eq(int(ProjectSettings.get_setting("physics/common/physics_ticks_per_second", 0)), 120, "fixed physics rate")
	expect_eq(String(ProjectSettings.get_setting("rendering/renderer/rendering_method", "")), "forward_plus", "Forward+ renderer")


func test_main_scene_instantiates() -> void:
	var packed := load("res://scenes/main.tscn") as PackedScene
	expect_true(packed != null, "main scene loads as PackedScene")
	if packed == null:
		return
	var instance := packed.instantiate()
	expect_true(instance != null, "main scene instantiates")
	if instance == null:
		return
	expect_true(instance is JCGameRoot, "main scene root uses JCGameRoot script")
	expect_true(instance.has_method("step_once"), "root exposes step_once")
	expect_true(instance.has_method("initialize"), "root exposes initialize")
	instance.free()


func test_main_scene_runs_in_tree() -> void:
	var previous: String = set_game_root("")
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		set_game_root(previous)
		return
	var instance := packed.instantiate() as JCGameRoot
	if instance == null:
		fail("main scene root is not JCGameRoot")
		set_game_root(previous)
		return

	scene_tree.root.add_child(instance)
	expect_true(instance.initialized, "_ready initialized the root")
	expect_true(instance.is_physics_processing(), "root runs in _physics_process")
	expect_true(instance.debug_log != null, "debug log exists")
	if instance.debug_log != null:
		for line: String in instance.debug_log.lines:
			expect_false(line.begins_with("[error]"), "no error logs on startup: %s" % line)
	instance._physics_process(JCGameRoot.FIXED_DT)
	instance._physics_process(JCGameRoot.FIXED_DT)
	expect_eq(instance.tick, 2, "physics frames advance tick")
	scene_tree.root.remove_child(instance)
	instance.free()
	set_game_root(previous)
