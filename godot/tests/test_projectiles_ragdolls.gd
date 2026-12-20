extends "res://tests/test_case.gd"

## W6.5/W6.6 presentation tests for JCGameRoot: the projectile/ragdoll snapshot
## blocks map onto presentation rows, an impact edge flashes the shared muzzle
## quad, a ragdoll row parks its actor node and keeps the pose hash, and the
## driver reads last_snapshot. Synthetic dictionaries only -- no extension, no
## installation, no wall clock.

const JCGameRoot = preload("res://scripts/game_root.gd")


func _root() -> Node:
	var game_root := JCGameRoot.new()
	return game_root


func test_projectile_rows_map_in_id_order() -> void:
	var game_root := _root()
	var rows: Array = game_root.projectile_presentation_rows({
		"rows": [
			{"id": 2, "kind": 2, "kind_name": "grenade", "placement": 1,
				"placement_name": "timed", "position": [1.0, 2.0, 3.0],
				"fuse_ticks_left": 42},
			{"id": 5, "kind": 1, "kind_name": "rocket", "placement": 2,
				"placement_name": "triggered", "position": [4.0, 5.0, 6.0],
				"fuse_ticks_left": 0},
		],
	})
	expect_eq(rows.size(), 2, "two rows")
	expect_eq(rows[0]["id"], 2, "id kept")
	expect_eq(rows[0]["kind_name"], "grenade", "kind name kept")
	expect_eq(rows[0]["placement_name"], "timed", "placement name kept")
	expect_eq(rows[0]["fuse_ticks_left"], 42, "fuse kept")
	expect_eq(rows[1]["id"], 5, "second id kept")
	game_root.free()


func test_malformed_projectile_block_is_empty_not_crashing() -> void:
	var game_root := _root()
	expect_eq(game_root.projectile_presentation_rows({}).size(), 0, "empty block")
	expect_eq(game_root.projectile_presentation_rows({"rows": "nope"}).size(), 0,
		"non-array rows")
	expect_eq(game_root.projectile_presentation_rows({"rows": [1, "x"]}).size(), 0,
		"non-dictionary entries")
	game_root.free()


func test_impact_edge_flashes_the_muzzle_quad() -> void:
	var game_root := _root()
	var flash := MeshInstance3D.new()
	flash.visible = false
	game_root.muzzle_flash = flash
	var applied: int = game_root.apply_projectile_state({
		"rows": [], "impacts": 1, "last_impact_effect": "bullit_rock",
	})
	expect_eq(applied, 0, "no rows applied")
	expect_eq(game_root.last_impact_effect, "bullit_rock", "material token recorded")
	expect_true(flash.visible, "impact edge shows the quad")
	expect_true(game_root.muzzle_flash_ticks_left > 0, "flash lifetime armed")
	flash.visible = false
	game_root.apply_projectile_state({"rows": [], "impacts": 1})
	expect_false(flash.visible, "no new impact edge, no re-flash")
	game_root.apply_projectile_state({"rows": [], "impacts": 1, "explosions": 1})
	expect_true(flash.visible, "a detonation also flashes")
	flash.visible = false
	game_root.apply_projectile_state({"rows": [], "impacts": 2})
	expect_true(flash.visible, "a later impact flashes again")
	flash.free()
	game_root.free()


func test_ragdoll_row_parks_the_actor_node() -> void:
	var game_root := _root()
	var actor := Node3D.new()
	game_root._actor_nodes_by_spawn[7] = actor
	var parts: Array = []
	for lane: int in range(11):
		parts.append({"position": [float(lane), 1.0, 2.0], "rotation": [0.0, 0.0, 0.0, 1.0]})
	var applied: int = game_root.apply_ragdoll_state({
		"rows": [
			{"spawn_index": 7, "logical_index": 7, "active": true,
				"ticks": 12, "pose_hash": 123456, "parts": parts},
			{"spawn_index": 99, "logical_index": 99, "active": true,
				"ticks": 1, "pose_hash": 1},
		],
	})
	expect_eq(applied, 1, "only the realized node is updated")
	expect_false(actor.visible, "the actor node is parked")
	expect_eq(int(actor.get_meta("ragdoll_pose_hash", 0)), 123456, "pose hash kept")
	expect_eq(game_root.ragdoll_rows.size(), 2, "both rows mapped")
	var poses: Array = game_root.ragdoll_part_pose_rows(game_root.ragdoll_rows[0])
	expect_eq(poses.size(), 11, "one pose row per part")
	expect_eq(poses[2]["name"], "head", "lane 2 is the head")
	expect_eq(poses[2]["position"], [2.0, 1.0, 2.0], "lane position carried")
	expect_eq(game_root.ragdoll_part_pose_rows(game_root.ragdoll_rows[1]).size(), 0,
		"missing parts yield no poses")
	actor.free()
	game_root.free()


func test_driver_reads_the_snapshot_blocks() -> void:
	var game_root := _root()
	game_root.last_snapshot = {
		"projectiles": {"rows": [{"id": 1, "kind": 2}], "impacts": 1,
			"last_impact_effect": "water_bullet"},
		"ragdolls": {"rows": [{"spawn_index": 3, "pose_hash": 9}], "count": 1},
	}
	game_root._drive_projectiles_and_ragdolls()
	expect_eq(game_root.projectile_rows.size(), 1, "projectile rows read")
	expect_eq(game_root.ragdoll_rows.size(), 1, "ragdoll rows read")
	expect_eq(game_root.last_impact_effect, "water_bullet", "impact token read")
	game_root.free()
