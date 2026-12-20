extends "res://tests/test_case.gd"

const JCHudLayer = preload("res://scripts/hud_layer.gd")
const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W6.2/W6.3 combat presentation: the combat HUD panel fields
## (health/armour/ammo/weapon/aim) from a synthetic snapshot block, the
## muzzle-flash edge state, the labelled audio skip, the destroyed-actor swap
## label and the native fire-sound id mapping (skip-guarded: it needs the C++
## extension).
##
## Pure GDScript where possible: no installation and no wall clock are needed,
## so the suite runs in a bare CI checkout (run_tests.gd contract).


func _hud() -> JCHudLayer:
	var hud := JCHudLayer.new()
	hud.ensure_built()
	hud.apply_layout(Vector2i(1280, 720))
	return hud


## One synthetic snapshot combat block (the JCCombatSnapshot field names the
## C++ bridge maps).
func _combat_block(overrides: Dictionary = {}) -> Dictionary:
	var block := {
		"weapon_id": 2,
		"weapon_name": "Assault Rifle",
		"ammo": 12,
		"magazine": 30,
		"reloading": false,
		"reload_ticks_left": 0,
		"cooldown_ticks_left": 0,
		"aiming": true,
		"zoom": false,
		"zoom_fov": 0.0,
		"shots": 3,
		"shot_sequence": 3,
		"last_hit_kind": 2,
		"last_hit_id": 10,
		"last_hit_distance": 8.0,
		"last_muzzle_effect": "WP_R_MZ",
		"last_fire_sound_id": 2,
		"health": 75.0,
		"max_health": 100.0,
		"armour": 20.0,
		"dead": false,
		"deaths": 0,
		"destroyed_actors": 0,
		"last_destroyed_spawn_index": -1,
		"last_destroyed_lod": "",
		"state_hash": 1,
	}
	block.merge(overrides, true)
	return block


## --- HUD combat panel ---------------------------------------------------------------


func test_combat_panel_fields_from_synthetic_snapshot() -> void:
	var hud := _hud()
	hud.apply_combat(_combat_block())
	expect_eq(hud.text_for("health"), "HP 75  AR 20", "health + armour text")
	expect_eq(hud.text_for("ammo"), "12 / 30", "ammo / magazine text")
	expect_eq(hud.text_for("weapon"), "Assault Rifle", "weapon name")
	expect_true(hud.elements["aim"].visible, "aim reticle visible while aiming")
	var panel := hud.elements["combat_panel"] as Control
	var fill := panel.get_node("HealthFill") as ColorRect
	expect_true(absf(fill.size.x - panel.size.x * 0.75) < 0.001, "health fill is 3/4 width")
	hud.free()


func test_combat_panel_reload_dead_and_no_magazine() -> void:
	var hud := _hud()
	hud.apply_combat(_combat_block({"reloading": true, "aiming": false}))
	expect_eq(hud.text_for("ammo"), "RELOAD", "reload read-out")
	expect_false(hud.elements["aim"].visible, "aim reticle hidden when not aiming")
	hud.apply_combat(_combat_block({"dead": true, "health": 0.0}))
	expect_eq(hud.text_for("weapon"), "DEAD", "dead read-out")
	expect_eq(hud.text_for("health"), "HP 0  AR 20", "zero health text")
	hud.apply_combat(_combat_block({"magazine": 0, "ammo": 0, "weapon_name": ""}))
	expect_eq(hud.text_for("ammo"), "-", "no-magazine read-out")
	hud.apply_combat(_combat_block({"health": 250.0, "max_health": 100.0}))
	var panel := hud.elements["combat_panel"] as Control
	var fill := panel.get_node("HealthFill") as ColorRect
	expect_true(fill.size.x <= panel.size.x + 0.001, "over-max health clamps the fill")
	hud.free()


## --- muzzle flash / audio / destroyed swap -------------------------------------------


func test_muzzle_flash_edges_and_labelled_audio_skip() -> void:
	var game_root := JCGameRoot.new()
	# No bridge, no HUD, no camera: every presentation step is a guarded
	# no-op or a labelled skip, never a crash.
	var block := _combat_block()
	game_root.apply_combat_state(block)
	expect_eq(game_root.muzzle_flash_ticks_left, JCGameRoot.MUZZLE_FLASH_TICKS, "flash armed")
	expect_eq(game_root._last_shot_sequence, 3, "shot edge recorded")
	expect_eq(game_root.combat_audio_skips, 1, "no bridge: fire sound is a labelled skip")
	# Same shot sequence: only ages the flash, no new audio attempt.
	game_root.apply_combat_state(block)
	expect_eq(game_root.muzzle_flash_ticks_left, JCGameRoot.MUZZLE_FLASH_TICKS - 1, "flash ages")
	expect_eq(game_root.combat_audio_skips, 1, "same sound id is not retried")
	# A new shot re-arms the flash.
	game_root.apply_combat_state(_combat_block({"shot_sequence": 4, "last_fire_sound_id": 4}))
	expect_eq(game_root.muzzle_flash_ticks_left, JCGameRoot.MUZZLE_FLASH_TICKS, "flash re-armed")
	expect_eq(game_root.combat_audio_skips, 2, "a new unmapped attempt is counted")
	game_root.free()


func test_destroyed_actor_hides_the_realized_node_with_a_label() -> void:
	var game_root := JCGameRoot.new()
	var node := Node3D.new()
	node.name = "actor_7"
	game_root._index_realized_actors({
		"outcomes": [
			{"status": "spawned", "spawn_index": 7, "node": node},
			{"status": "skipped", "spawn_index": 8, "node": null},
		],
	})
	expect_eq(game_root._actor_nodes_by_spawn.size(), 1, "only spawned nodes are indexed")
	game_root.apply_combat_state(_combat_block(
			{"last_destroyed_spawn_index": 7, "last_destroyed_lod": "wreck.lod"}))
	expect_false(node.visible, "destroyed actor node hidden")
	expect_eq(str(node.get_meta("destroyed_lod", "")), "wreck.lod", "swap lod labelled")
	expect_eq(str(game_root._destroyed_labels.get(7, "")), "wreck.lod", "destroyed map")
	node.free()
	game_root.free()


## --- native sound-id mapping (needs the C++ extension) -------------------------------


func test_weapon_fire_sound_name_mapping() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return  # no extension: skip-guarded
	var bridge: Object = ClassDB.instantiate("JCGameBridge")
	expect_eq(str(bridge.weapon_fire_sound_name(2)), "WP_R_F", "rifle family")
	expect_eq(str(bridge.weapon_fire_sound_name(7)), "WP_SG_F", "shotgun family")
	expect_eq(str(bridge.weapon_fire_sound_name(99)), "", "unknown id is empty, never guessed")
