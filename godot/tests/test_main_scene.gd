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


func test_main_scene_tree_structure() -> void:
	# Playability plan W0.3: GameRoot -> World3D, PlayerRig (+ Camera),
	# HudLayer, MovieLayer, MenuLayer, Audio (+ Music/Sfx/Dialogue players).
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		return
	var instance := packed.instantiate()
	if instance == null:
		fail("main scene instantiates")
		return
	expect_true(instance.get_node_or_null(^"World3D") is Node3D, "World3D is a Node3D")
	expect_true(instance.get_node_or_null(^"PlayerRig") is Node3D, "PlayerRig is a Node3D")
	expect_true(instance.get_node_or_null(^"PlayerRig/Camera") is Camera3D, "PlayerRig has a Camera3D child Camera")
	expect_true(instance.get_node_or_null(^"HudLayer") is CanvasLayer, "HudLayer is a CanvasLayer")
	expect_true(instance.get_node_or_null(^"MovieLayer") is Node, "MovieLayer is a Node")
	expect_true(instance.get_node_or_null(^"MenuLayer") is Node, "MenuLayer is a Node")
	var audio: Node = instance.get_node_or_null(^"Audio")
	expect_true(audio is Node, "Audio is a Node")
	if audio != null:
		expect_true(audio.get_node_or_null(^"Music") is AudioStreamPlayer, "Audio has a Music player")
		expect_true(audio.get_node_or_null(^"Sfx") is AudioStreamPlayer, "Audio has an Sfx player")
		expect_true(audio.get_node_or_null(^"Dialogue") is AudioStreamPlayer, "Audio has a Dialogue player")
	instance.free()


func test_main_scene_runs_ten_ticks() -> void:
	# W0.3 acceptance: the headless main-scene test finds the nodes and runs
	# 10 ticks; W0.5: the integer tick advances exactly once per step.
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
	expect_true(instance.world_3d != null, "root resolved the World3D node")
	expect_true(instance.player_rig != null, "root resolved the PlayerRig node")
	expect_true(instance.camera != null, "root resolved the PlayerRig/Camera node")
	expect_true(instance.hud_layer != null, "root resolved the HudLayer node")
	expect_true(instance.movie_layer != null, "root resolved the MovieLayer node")
	expect_true(instance.menu_layer != null, "root resolved the MenuLayer node")
	expect_true(instance.audio_node != null, "root resolved the Audio node")
	expect_true(instance.music_player != null, "root resolved the Music player")
	expect_true(instance.sfx_player != null, "root resolved the Sfx player")
	expect_true(instance.dialogue_player != null, "root resolved the Dialogue player")
	for _index: int in range(10):
		instance._physics_process(JCGameRoot.FIXED_DT)
	expect_eq(instance.tick, 10, "10 physics frames advance the tick to 10")
	expect_eq(instance.state_hash(), instance.tick, "state hash tracks the tick")
	if instance.debug_log != null:
		for line: String in instance.debug_log.lines:
			expect_false(line.begins_with("[error]"), "no error logs during ticks: %s" % line)
	scene_tree.root.remove_child(instance)
	instance.free()
	set_game_root(previous)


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
