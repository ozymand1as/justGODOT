extends SceneTree

const JCTestCase = preload("res://tests/test_case.gd")
const JCAssetManifest = preload("res://scripts/asset_manifest.gd")

## Headless GDScript test runner for the M0 skeleton.
##
## Usage:
##   godot --headless --path godot --script res://tests/run_tests.gd
##
## Exit code 0 when every test passes, 1 when any test fails, 2 when a suite
## cannot be loaded. The runner needs no C++ extension and no original game
## files, so CI can run it on an empty checkout.

const TEST_SUITES: Array[String] = [
	"res://tests/test_asset_manifest.gd",
	"res://tests/test_anim_state.gd",
	"res://tests/test_agent_ai.gd",
	"res://tests/test_ai_bridge.gd",
	"res://tests/test_audio_bridge.gd",
	"res://tests/test_camera_rig.gd",
	"res://tests/test_character_skinned.gd",
	"res://tests/test_combat_hud.gd",
	"res://tests/test_diagnostics.gd",
	"res://tests/test_diagnostics_output.gd",
	"res://tests/test_frame4230_capture.gd",
	"res://tests/test_frontend_menu.gd",
	"res://tests/test_frontend_settings.gd",
	"res://tests/test_game_bridge.gd",
	"res://tests/test_game_content.gd",
	"res://tests/test_game_root.gd",
	"res://tests/test_game_terrain.gd",
	"res://tests/test_hud_art.gd",
	"res://tests/test_hud_layer.gd",
	"res://tests/test_minimap.gd",
	"res://tests/test_input_bridge.gd",
	"res://tests/test_loading_pause.gd",
	"res://tests/test_material_plan.gd",
	"res://tests/test_mission_bridge.gd",
	"res://tests/test_mission_world.gd",
	"res://tests/test_main_scene.gd",
	"res://tests/test_movie_layer.gd",
	"res://tests/test_parachute.gd",
	"res://tests/test_particle_layer.gd",
	"res://tests/test_physics_vehicle.gd",
	"res://tests/test_projectiles_ragdolls.gd",
	"res://tests/test_prop_batching.gd",
	"res://tests/test_save_load_ui.gd",
	"res://tests/test_shadow_mask.gd",
	"res://tests/shader_pixels.gd",
	"res://tests/test_sky_water.gd",
	"res://tests/test_streaming.gd",
	"res://tests/test_terrain_render.gd",
	"res://tests/test_texture_material.gd",
	"res://tests/test_vegetation.gd",
	"res://tests/test_water_locomotion.gd",
	"res://tests/test_water_fx.gd",
]


var _ran: bool = false


## SceneTree.root is not ready during _initialize(), so suites run on the first
## main-loop iteration and the tree exits immediately afterwards.
func _initialize() -> void:
	pass


func _process(_delta: float) -> bool:
	if _ran:
		return true
	_ran = true
	_run_suites()
	return true


func _run_suites() -> void:
	var total: int = 0
	var passed: int = 0
	var failed: int = 0
	var suite_load_failures: int = 0

	for suite_path: String in TEST_SUITES:
		var script := load(suite_path) as GDScript
		if script == null or not script.can_instantiate():
			print("[ERROR] cannot load suite %s" % suite_path)
			suite_load_failures += 1
			continue
		var suite := script.new() as JCTestCase
		if suite == null:
			print("[ERROR] %s does not extend JCTestCase" % suite_path)
			suite_load_failures += 1
			continue
		suite.scene_tree = self

		for method_name: String in _test_method_names(script):
			total += 1
			suite.begin_test("%s::%s" % [suite_path.get_file(), method_name])
			var failures_before: int = suite.failures.size()
			suite.call(method_name)
			if suite.failures.size() == failures_before:
				passed += 1
				print("[PASS] %s" % suite.current_test)
			else:
				failed += 1
				for index: int in range(failures_before, suite.failures.size()):
					print("[FAIL] %s" % suite.failures[index])

	print("")
	print("Ran %d test(s): %d passed, %d failed, %d suite load error(s)" % [total, passed, failed, suite_load_failures])
	print("Engine %s, JC_GAME_ROOT='%s'" % [Engine.get_version_info().get("string", "unknown"), JCAssetManifest.game_root_from_environment()])

	if failed > 0 or suite_load_failures > 0 or total == 0:
		quit(1 if failed > 0 or suite_load_failures > 0 else 2)
		return
	quit(0)


func _test_method_names(script: GDScript) -> Array[String]:
	var names: Array[String] = []
	for method: Dictionary in script.get_script_method_list():
		var method_name: String = String(method.get("name", ""))
		if not method_name.begins_with("test_"):
			continue
		var args: Array = method.get("args", [])
		if not args.is_empty():
			continue
		names.append(method_name)
	names.sort()
	return names
