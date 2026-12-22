extends "res://tests/test_case.gd"

## Tests for the W13.1 static prop batching layer
## (docs/playability-plan.md W13.1; godot/scripts/prop_batch_layer.gd): the
## MultiMesh-per-family structure, the documented budget flush rule, the LOD
## threshold selection over the decoded chain, the pinned attach order, the
## async-vs-sync decode equality (plan hash + node census + simulation hash)
## and the native plan report cross-check when the extension is loaded.
## Synthetic nodes only - no install root, no corpus, no wall clock.
##
## The layer's no-extension mirror keeps most cases runnable on a bare
## checkout; the native report case returns early without JCGameBridge.

const JCPropBatchLayer = preload("res://scripts/prop_batch_layer.gd")


class FakeBridge extends RefCounted:
	var hash_value := 1234
	var step_calls := 0

	func state_hash() -> int:
		return hash_value

	func step_input(_frame: Dictionary) -> Dictionary:
		step_calls += 1
		hash_value += 1
		return {"disposition": "ok"}


func _layer() -> Node3D:
	return JCPropBatchLayer.new()


func _prop(mesh: Mesh, x: float, family: String, lod_levels: int = 1,
		lod_meshes: Array = []) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	node.mesh = mesh
	node.position = Vector3(x, 0.0, 0.0)
	node.set_meta("batch_family", family)
	node.set_meta("lod_levels", lod_levels)
	if not lod_meshes.is_empty():
		node.set_meta("lod_meshes", lod_meshes)
	return node


func _free_nodes(nodes: Array) -> void:
	for entry: Variant in nodes:
		if entry is Node and is_instance_valid(entry):
			(entry as Node).free()


func test_batch_layer_groups_shared_families() -> void:
	begin_test("test_batch_layer_groups_shared_families")
	var mesh := BoxMesh.new()
	var nodes: Array = [
		_prop(mesh, 0.0, "a"), _prop(mesh, 1.0, "a"), _prop(mesh, 2.0, "a"),
		_prop(mesh, 3.0, "b"), _prop(mesh, 4.0, "b"),
		_prop(mesh, 5.0, "c"),
	]
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	expect_eq(report.get("disposition", ""), "ok", "the build is ok")
	expect_eq(int(report.get("batch_count", 0)), 3, "three batches (a, b, c)")
	expect_eq(int(report.get("batched_instances", 0)), 5, "a and b batch 5 instances")
	expect_eq(int(report.get("single_instances", 0)), 1, "c stays individual")
	var census: Dictionary = report.get("node_census", {})
	expect_eq(int(census.get("batch_nodes", 0)), 2, "two MultiMeshInstance3D nodes")
	expect_eq(int(census.get("multimesh_instances", 0)), 5, "five instanced props")
	expect_eq(int(census.get("individual_groups", 0)), 1, "one individual group")
	expect_eq(int(census.get("hidden_sources", 0)), 5, "batched originals are hidden")
	expect_eq(layer.batch_nodes.size(), 2, "the layer exposes its batch nodes")
	expect_eq(layer.batch_nodes[0].multimesh.instance_count, 3, "family a holds 3")
	expect_eq(layer.batch_nodes[1].multimesh.instance_count, 2, "family b holds 2")
	layer.free()
	_free_nodes(nodes)


func test_budget_flushes_batches() -> void:
	begin_test("test_budget_flushes_batches")
	var mesh := BoxMesh.new()
	var nodes: Array = []
	for index in range(5):
		nodes.append(_prop(mesh, float(index), "crate"))
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO, {
		"max_instances_per_batch": 2,
	})
	expect_eq(int(report.get("batch_count", 0)), 3, "5 instances over a budget of 2")
	expect_eq(int(report.get("flushed_batches", 0)), 2, "two full batches flushed")
	expect_eq(int(report.get("batched_instances", 0)), 4, "two batches of two")
	expect_eq(int(report.get("single_instances", 0)), 1, "the tail stays individual")
	expect_eq(layer.batch_nodes.size(), 2, "only the two pairs become MultiMesh")
	expect_eq(layer.batch_nodes[0].multimesh.instance_count, 2, "first batch full")
	expect_eq(layer.batch_nodes[1].multimesh.instance_count, 2, "second batch full")
	var census: Dictionary = report.get("node_census", {})
	expect_eq(int(census.get("hidden_sources", 0)), 4, "the four batched originals hide")
	layer.free()
	_free_nodes(nodes)


func test_budget_cap_drops_and_counts() -> void:
	begin_test("test_budget_cap_drops_and_counts")
	var mesh := BoxMesh.new()
	var nodes: Array = [
		_prop(mesh, 0.0, "a"), _prop(mesh, 1.0, "b"), _prop(mesh, 2.0, "b"),
	]
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO, {
		"max_instances_per_batch": 1,
		"max_batches": 1,
	})
	expect_eq(int(report.get("batch_count", 0)), 1, "the cap keeps one batch")
	expect_eq(int(report.get("dropped_batches", 0)), 2, "b's two batches are counted")
	expect_eq(int(report.get("dropped_instances", 0)), 2, "two instances are counted")
	layer.free()
	_free_nodes(nodes)


func test_lod_threshold_selection() -> void:
	begin_test("test_lod_threshold_selection")
	var base := BoxMesh.new()
	var near_mesh := BoxMesh.new()
	var mid_mesh := BoxMesh.new()
	var far_mesh := BoxMesh.new()
	var chain: Array = [near_mesh, mid_mesh, far_mesh]
	var nodes: Array = [
		_prop(base, 0.0, "palm", 3, chain),
		_prop(base, 1.0, "palm", 3, chain), # 1 m -> level 0
		_prop(base, 500.0, "palm", 3, chain),
		_prop(base, 501.0, "palm", 3, chain), # ~500 m -> level 1
		_prop(base, 2000.0, "palm", 3, chain),
		_prop(base, 2001.0, "palm", 3, chain), # 2 km -> level 2
	]
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	var groups: Array = report.get("groups", [])
	expect_eq(groups.size(), 3, "one batch per LOD level")
	for index in range(groups.size()):
		expect_eq(int((groups[index] as Dictionary).get("lod_level", -1)), index,
			"the LOD level follows the native distance band")
	expect_eq(int(report.get("lod_bands", [])[0]), 256, "the near band is 256 m")
	expect_eq(int(report.get("lod_bands", [])[1]), 1024, "the far band is 1024 m")
	expect_eq(str(report.get("lod_threshold_provenance", "")), "native",
		"the thresholds are labelled native")
	expect_eq(layer.batch_nodes[0].multimesh.mesh, near_mesh, "level 0 uses the chain's mesh")
	expect_eq(layer.batch_nodes[1].multimesh.mesh, mid_mesh, "level 1 uses the chain's mesh")
	expect_eq(layer.batch_nodes[2].multimesh.mesh, far_mesh, "level 2 uses the chain's mesh")
	layer.free()
	_free_nodes(nodes)


func test_lod_distance_scale_moves_the_bands() -> void:
	begin_test("test_lod_distance_scale_moves_the_bands")
	var base := BoxMesh.new()
	var chain: Array = [BoxMesh.new(), BoxMesh.new(), BoxMesh.new()]
	var nodes: Array = [_prop(base, 130.0, "palm", 3, chain)]
	var layer := _layer()
	var normal: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	expect_eq(int(((normal.get("groups", []) as Array)[0] as Dictionary).get("lod_level", -1)), 0,
		"130 m stays in the near band at scale 1")
	expect_eq(int(normal.get("lod_bands", [])[0]), 256, "the default near band")
	layer.set_lod_distance_scale(0.5)
	var scaled: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	expect_eq(int(scaled.get("lod_bands", [])[0]), 128, "the near band follows the scale")
	expect_eq(int(scaled.get("lod_bands", [])[1]), 512, "the far band follows the scale")
	expect_eq(int(((scaled.get("groups", []) as Array)[0] as Dictionary).get("lod_level", -1)), 1,
		"130 m is 260 m at half scale -> the middle band")
	layer.set_lod_distance_scale(1.0)
	layer.free()
	_free_nodes(nodes)


func test_attach_order_is_pinned() -> void:
	begin_test("test_attach_order_is_pinned")
	var mesh := BoxMesh.new()
	var nodes: Array = [
		_prop(mesh, 0.0, "a"), _prop(mesh, 1.0, "b"), _prop(mesh, 2.0, "a"),
	]
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	# First-seen family order (a then b), a's items in caller order: [0, 2, 1].
	expect_eq(str(report.get("attach_order", [])), str([0, 2, 1]),
		"the attach order is plan order")
	var batches: Array = report.get("groups", [])
	expect_eq(int((batches[0] as Dictionary).get("batch", -1)), 0, "batch 0 is first")
	expect_eq(int((batches[1] as Dictionary).get("batch", -1)), 1, "batch 1 follows")
	layer.free()
	_free_nodes(nodes)


func test_material_conflict_counted() -> void:
	begin_test("test_material_conflict_counted")
	var mesh := BoxMesh.new()
	var first := _prop(mesh, 0.0, "a")
	var second := _prop(mesh, 1.0, "a")
	first.material_override = StandardMaterial3D.new()
	second.material_override = StandardMaterial3D.new()
	var nodes: Array = [first, second]
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO)
	expect_eq(int(report.get("batch_count", 0)), 1, "one family batch")
	expect_eq(int((report.get("node_census", {}) as Dictionary).get("multimesh_instances", 0)), 2,
		"both instances batch")
	# The conflict is counted in the layer's report (the second node's
	# material differs from the batch's first material).
	expect_eq(int(report.get("material_conflicts", 0)), 1, "one material conflict counted")
	expect_eq(layer.batch_nodes.size(), 1, "one MultiMesh node")
	layer.free()
	_free_nodes(nodes)


func test_async_decode_matches_sync() -> void:
	begin_test("test_async_decode_matches_sync")
	var mesh := BoxMesh.new()
	var chain: Array = [BoxMesh.new(), BoxMesh.new(), BoxMesh.new()]

	var sync_nodes: Array = []
	var async_nodes: Array = []
	for index in range(8):
		var distance := float(index) * 400.0
		sync_nodes.append(_prop(mesh, distance, "palm_%d" % (index % 3), 3, chain))
		async_nodes.append(_prop(mesh, distance, "palm_%d" % (index % 3), 3, chain))

	var sync_layer := _layer()
	var sync_report: Dictionary = sync_layer.build_from_nodes(sync_nodes, Vector3.ZERO)
	var async_layer := _layer()
	var async_report: Dictionary = async_layer.build_from_nodes(async_nodes, Vector3.ZERO, {
		"async_decode": true,
	})
	expect_true(bool(async_report.get("decode_worker", false)),
		"the async build decoded on WorkerThreadPool")
	expect_false(bool(sync_report.get("decode_worker", true)),
		"the sync build decoded inline")
	expect_eq(int(async_report.get("plan_hash", 0)), int(sync_report.get("plan_hash", -1)),
		"the plan hash is identical")
	expect_eq(str(async_report.get("attach_order", [])), str(sync_report.get("attach_order", [])),
		"the attach order is identical")
	expect_eq(str(async_report.get("node_census", {})), str(sync_report.get("node_census", {})),
		"the node census is identical")
	expect_eq(str(async_report.get("groups", [])), str(sync_report.get("groups", [])),
		"the planned groups are identical")
	expect_eq(int(async_report.get("decode_mismatches", -1)), 0,
		"the worker's LOD decode matches the authoritative plan")
	sync_layer.free()
	async_layer.free()
	_free_nodes(sync_nodes)
	_free_nodes(async_nodes)


func test_batching_preserves_simulation_hash() -> void:
	begin_test("test_batching_preserves_simulation_hash")
	var mesh := BoxMesh.new()
	var nodes: Array = [_prop(mesh, 0.0, "a"), _prop(mesh, 1.0, "a")]
	var bridge := FakeBridge.new()
	var layer := _layer()
	var report: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO, {
		"game_bridge": bridge,
	})
	expect_eq(int(report.get("simulation_hash_before", -1)), 1234, "the hash is captured")
	expect_eq(int(report.get("simulation_hash_after", -1)), 1234, "the hash is unchanged")
	expect_true(bool(report.get("simulation_hash_unchanged", false)),
		"batching never advances the session")
	expect_eq(bridge.step_calls, 0, "the layer never steps the simulation")
	expect_eq(bridge.hash_value, 1234, "the fake bridge state is untouched")
	layer.free()
	_free_nodes(nodes)


func test_native_plan_report_matches_layer() -> void:
	begin_test("test_native_plan_report_matches_layer")
	if not ClassDB.class_exists("JCGameBridge"):
		return # extension not loaded; nothing to test
	var bridge: Object = ClassDB.instantiate("JCGameBridge")
	var families := PackedStringArray(["a", "b", "a", "c", "a"])
	var levels := PackedInt32Array([3, 1, 3, 2, 3])
	var distances := PackedFloat32Array([10.0, 10.0, 500.0, 2000.0, 20.0])
	var native: Dictionary = bridge.prop_batch_plan_report(families, levels, distances, 2, 0)
	expect_eq(str(native.get("disposition", "")), "ok", "the native plan is ok")
	expect_eq(int(native.get("lod_bands", [])[0]), 256, "the native near band")
	expect_eq(int(native.get("lod_bands", [])[1]), 1024, "the native far band")
	expect_eq(str(native.get("lod_threshold_provenance", "")), "native",
		"the native thresholds are labelled")

	var mesh := BoxMesh.new()
	var nodes: Array = []
	for index in range(families.size()):
		nodes.append(_prop(mesh, distances[index], families[index], levels[index]))
	var layer := _layer()
	var local: Dictionary = layer.build_from_nodes(nodes, Vector3.ZERO, {
		"max_instances_per_batch": 2,
	})
	# The layer prefixes its family keys ("family:"), the raw seam does not:
	# compare the plan structure with the prefix normalized away.
	expect_eq(_normalized_groups(local.get("groups", [])), _normalized_groups(native.get("groups", [])),
		"the GDScript mirror and the native seam plan the same groups")
	expect_eq(int(local.get("batch_count", 0)), int(native.get("batch_count", -1)),
		"the batch counts agree")
	expect_eq(int(local.get("flushed_batches", 0)), int(native.get("flushed_batches", -1)),
		"the flush counts agree")
	# W13.2: the optional per-item triangle census feeds the stats block.
	var triangled: Dictionary = bridge.prop_batch_plan_report(
		families, levels, distances, 2, 0, PackedInt64Array([30, 20, 10, 5, 15]))
	var stats: Dictionary = triangled.get("stats", {})
	expect_eq(int(triangled.get("batched_triangles", -1)), 45, "the batched triangle total")
	expect_eq(int(triangled.get("single_triangles", -1)), 35, "the single triangle total")
	expect_eq(int(stats.get("meshes", -1)), 5, "every instance is a mesh")
	expect_eq(int(stats.get("draws", -1)), 4, "one draw per batch")
	expect_eq(int(stats.get("triangles", -1)), 80, "the summed triangle total")
	expect_eq(int(stats.get("plan_hash", 0)), int(triangled.get("plan_hash", -1)),
		"the stats carry the grouping digest")
	expect_eq(str(bridge.prop_batch_plan_report(families, levels, distances, 2, 0,
		PackedInt64Array([1])).get("disposition", "")), "error",
		"a mismatched triangle census is rejected")
	layer.free()
	_free_nodes(nodes)


## One text row per group with the layer's family prefix normalized away.
func _normalized_groups(groups: Array) -> String:
	var parts := PackedStringArray()
	for entry: Variant in groups:
		var row := entry as Dictionary
		var family := str(row.get("family", ""))
		if family.begins_with("family:"):
			family = family.substr("family:".length())
		parts.append("%s/%d/%d/%s" % [
			family, int(row.get("lod_level", 0)), int(row.get("batch", 0)),
			str(row.get("items", [])),
		])
	return "|".join(parts)
