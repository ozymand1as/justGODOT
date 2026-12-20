extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W6.4 agent AI presentation: the snapshot agents block maps to
## presentation rows (activity -> shared anim vocabulary), realized actor nodes
## receive facing yaw + activity metadata, and an empty/malformed block is a
## guarded no-op. Headless-safe: no installation, no C++ extension needed.


## One synthetic snapshot agents block (the fields JCGameBridge maps).
func _agents_block() -> Dictionary:
	return {
		"managed": 2,
		"dead": 0,
		"over_budget": 0,
		"state_counts": [1, 1, 0, 0, 0, 0],
		"rows": [
			{
				"spawn_index": 4,
				"activity": 1,
				"activity_name": "patrol",
				"faction": 3,
				"faction_name": "military",
				"aim_yaw": 0.5,
				"aim_pitch": 0.0,
				"moving": true,
				"firing": false,
				"health": 100.0,
				"anim_state": 1,
				"anim_state_name": "walk",
				"anim_time": 0.25,
			},
			{
				"spawn_index": 9,
				"activity": 3,
				"activity_name": "engage",
				"faction": 3,
				"faction_name": "military",
				"aim_yaw": -1.25,
				"aim_pitch": 0.1,
				"moving": false,
				"firing": true,
				"health": 40.0,
				"anim_state": 8,
				"anim_state_name": "fire",
				"anim_time": 0.5,
			},
		],
		"state_hash": 1234,
	}


func test_presentation_rows_map_activity_to_anim() -> void:
	var game_root := JCGameRoot.new()
	var rows: Array = game_root.agent_presentation_rows(_agents_block())
	expect_eq(rows.size(), 2, "one presentation row per agent row")
	expect_eq(rows[0]["spawn_index"], 4, "spawn index kept")
	expect_eq(rows[0]["anim_state"], 1, "patrol maps to Walk")
	expect_eq(rows[1]["anim_state"], 8, "engage maps to Fire")
	expect_true(rows[1]["firing"], "firing read-out kept")
	expect_true(absf(float(rows[1]["yaw"]) + 1.25) < 0.0001, "aim yaw kept")
	# A row without an explicit anim_state falls back to the activity table.
	var fallback: Dictionary = {"rows": [{"spawn_index": 1, "activity": 5}]}
	var mapped: Array = game_root.agent_presentation_rows(fallback)
	expect_eq(mapped[0]["anim_state"], 14, "dead activity maps to Dead")
	expect_eq(mapped[0]["activity_name"], "unknown", "missing name is labelled")
	game_root.free()


func test_apply_agent_ai_state_updates_nodes() -> void:
	var game_root := JCGameRoot.new()
	var first := Node3D.new()
	var second := Node3D.new()
	game_root._actor_nodes_by_spawn = {4: first, 9: second}
	var applied: int = game_root.apply_agent_ai_state(_agents_block())
	expect_eq(applied, 2, "both realized nodes updated")
	expect_true(absf(first.rotation.y - 0.5) < 0.0001, "patrol yaw applied")
	expect_true(absf(second.rotation.y + 1.25) < 0.0001, "engage yaw applied")
	expect_eq(str(first.get_meta("ai_activity", "")), "patrol", "activity metadata")
	expect_eq(int(second.get_meta("ai_anim_state", -1)), 8, "anim metadata")
	# An unknown spawn index is a skip, never a crash.
	var sparse: Dictionary = {"rows": [{"spawn_index": 77, "activity": 0}]}
	expect_eq(game_root.apply_agent_ai_state(sparse), 0, "unrealized agent is a skip")
	first.free()
	second.free()
	game_root.free()


func test_empty_block_is_guarded() -> void:
	var game_root := JCGameRoot.new()
	expect_eq(game_root.agent_presentation_rows({}).size(), 0, "empty block -> no rows")
	expect_eq(game_root.apply_agent_ai_state({}), 0, "empty block -> nothing applied")
	var malformed: Dictionary = {"rows": "not an array"}
	expect_eq(game_root.agent_presentation_rows(malformed).size(), 0, "malformed rows guarded")
	game_root.free()
