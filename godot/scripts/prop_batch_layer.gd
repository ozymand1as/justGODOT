extends Node3D
## W13.1 static prop batching layer (docs/playability-plan.md W13.1).
##
## Generalizes the W2.6 vegetation instancing shape to static world props:
## nodes that share a mesh family (the node's `batch_family` metadata, then the
## `.rbm` reference the world assembler records, then the mesh resource path)
## become ONE MultiMeshInstance3D per (family, LOD level, budget batch) instead
## of one MeshInstance3D each. Actor gameplay nodes (agents/vehicles with AI or
## physics) never enter this layer: the caller passes only static prop nodes,
## so their gameplay identity stays individual.
##
## Budget (documented, pinned by tests): a MultiMesh batch holds at most
## `max_instances_per_batch` instances (default 1024). A full batch flushes and
## the next one starts in item order; `max_batches` (0 = unbounded) caps the
## total and the dropped tail is COUNTED, never silent. The grouping/budget
## rule is the pure C++ seam `just_godot::jc_plan_prop_batches` exposed by
## JCGameBridge.prop_batch_plan_report(); the GDScript `_plan_local` mirror is
## the no-extension fallback (same rule, documented).
##
## LOD: per prop by distance. The thresholds (256 m / 1024 m) are the NATIVE
## streaming bands shared with JCStreamingBridge (`jc_prop_lod_level_index`);
## the decoded input is the `.lod` chain length (node metadata `lod_levels`, or
## the `lod_meshes` array) and the chain's meshes when the producer supplies
## them. The optional float in a `.lod` file is NOT a threshold (docs section
## 2.3: unknown semantics), so no decoded threshold is invented.
##
## Async decode with deterministic attach order: the per-instance LOD decode
## (pure arithmetic over plain arrays prepared on the main thread) runs on
## WorkerThreadPool when `async_decode` is set; ATTACH always runs on the main
## thread in plan order (batch index ascending), never in decode-completion
## order. Godot resources (Mesh/Material) are never touched off-thread, so the
## async result is bit-identical to the synchronous one (a test toggles the
## mode and compares the plan hash, the attach order and the node census, plus
## the simulation state hash when a bridge is supplied).
##
## Provenance: NATIVE layer over decoded inputs. The family key and the budget
## are native choices; the LOD chain length and meshes are decoded when they
## come from a parsed `.lod`; the thresholds are labelled native.

## The native LOD bands, shared with the streaming LOD policy.
const NATIVE_LOD_NEAR_METERS := 256.0
const NATIVE_LOD_FAR_METERS := 1024.0
## The documented batching budget (see the file comment).
const DEFAULT_MAX_INSTANCES_PER_BATCH := 1024
const DEFAULT_MAX_BATCHES := 0
const BATCH_NODE_PREFIX := "PropBatch_"


## Shared decode sink: the WorkerThreadPool task writes through this object
## (GDScript lambdas capture locals by value; object members stay shared).
class LodDecodeSink extends RefCounted:
	var levels: Array = []

	func store(index: int, value: int) -> void:
		levels[index] = value

## The FNV-1a 64-bit constants (the plan digest, mirroring the C++ seam).
const FNV_OFFSET_BASIS := 1469598103934665603
const FNV_PRIME := 1099511628211

## One MultiMeshInstance3D per attached batch, in attach order.
var batch_nodes: Array[MultiMeshInstance3D] = []
## The last build report (deterministic; no wall clock).
var last_report: Dictionary = {}
## Native LOD distance scale (1.0 = the documented bands). The front-end
## Scene Complexity setting drives it through set_lod_distance_scale(); a
## larger value keeps the finer mesh visible farther away. The scale is a
## native policy, not a decoded threshold.
var lod_distance_scale: float = 1.0


## Sets the native LOD distance scale (clamped to a usable band).
func set_lod_distance_scale(scale: float) -> void:
	lod_distance_scale = clampf(scale, 0.1, 10.0)


## Removes every batch node this layer created and resets the report.
func clear() -> void:
	for node: MultiMeshInstance3D in batch_nodes:
		if is_instance_valid(node):
			node.free()
	batch_nodes.clear()
	last_report = {}


## Batches the given static prop nodes. `nodes` is the caller's ordered list
## (only static props: actors with gameplay stay out). `camera_position` is the
## LOD distance reference (the player/camera). `options`:
##   game_bridge: Object with prop_batch_plan_report/state_hash (optional),
##   parent: Node that owns the batch nodes (default this layer),
##   max_instances_per_batch: int (default 1024),
##   max_batches: int (default 0 = unbounded),
##   async_decode: bool (default false; WorkerThreadPool when available),
##   hide_sources: bool (default true; batched originals go invisible, they
##     stay in the tree so name lookups keep working).
## Returns the report Dictionary (fixed field order).
func build_from_nodes(nodes: Array, camera_position: Vector3, options: Dictionary = {}) -> Dictionary:
	clear()
	var bridge: Object = options.get("game_bridge", null)
	var parent: Node = options.get("parent", self)
	if parent == null:
		parent = self
	var max_instances: int = int(
		options.get("max_instances_per_batch", DEFAULT_MAX_INSTANCES_PER_BATCH)
	)
	var max_batches: int = int(options.get("max_batches", DEFAULT_MAX_BATCHES))
	var async_decode: bool = bool(options.get("async_decode", false))
	var hide_sources: bool = bool(options.get("hide_sources", true))
	var simulation_hash_before := -1
	if bridge != null and bridge.has_method("state_hash"):
		simulation_hash_before = int(bridge.state_hash())

	# 1. Prepare (main thread only): every Godot object read happens here.
	# The batch nodes are parented under `parent`, so their instance
	# transforms are relative to it (a global transform would double-apply a
	# transformed world root).
	var parent_transform := Transform3D.IDENTITY
	if parent is Node3D and (parent as Node3D).is_inside_tree():
		parent_transform = (parent as Node3D).global_transform
	var prepared: Array = []
	var families := PackedStringArray()
	var chain_lengths := PackedInt32Array()
	var distances := PackedFloat32Array()
	var unique = 0
	for entry: Variant in nodes:
		if not (entry is MeshInstance3D) or not is_instance_valid(entry):
			continue
		var instance := entry as MeshInstance3D
		if instance.mesh == null:
			continue
		var family := _family_key(instance, unique)
		if family.begins_with("unique:"):
			unique += 1
		var distance := _world_position(instance).distance_to(camera_position)
		# Apply the native LOD distance scale before both the worker decode and
		# the plan see the distance, so they stay identical by construction.
		if lod_distance_scale > 0.0:
			distance /= lod_distance_scale
		prepared.append({
			"node": instance,
			"family": family,
			"lod_levels": _lod_levels(instance),
			"distance": distance,
			"transform": _relative_transform(instance, parent_transform),
			"material_signature": _material_signature(instance),
		})
		families.append(family)
		chain_lengths.append(_lod_levels(instance))
		distances.append(distance)

	# 2. Decode (off-thread when asked): the pure LOD selection over plain data.
	var decoded := _decode_lod_levels(chain_lengths, distances, async_decode)
	var decoded_levels: Array = decoded.get("lod_levels", [])

	# 3. Plan: the C++ seam through the bridge, or the documented mirror.
	var plan := _plan(families, chain_lengths, distances, max_instances, max_batches, bridge)

	# 4. Attach strictly in plan order on the main thread.
	var groups: Array = plan.get("groups", [])
	var attach_order: Array = []
	var batch_nodes_built := 0
	var individual_groups := 0
	var hidden_sources := 0
	var multimesh_instances := 0
	var lod_applied := 0
	var material_conflicts := 0
	var planned_levels: Dictionary = {}
	for group: Variant in groups:
		var row := group as Dictionary
		var items: Array = row.get("items", [])
		var level := int(row.get("lod_level", 0))
		for item_index: Variant in items:
			attach_order.append(int(item_index))
			planned_levels[int(item_index)] = level
		if items.size() < 2:
			individual_groups += 1
			continue
		var source: MeshInstance3D = prepared[int(items[0])]["node"]
		var mesh := _mesh_for(source, level)
		if mesh == null:
			continue
		var multimesh := MultiMesh.new()
		multimesh.transform_format = MultiMesh.TRANSFORM_3D
		multimesh.mesh = mesh
		multimesh.instance_count = items.size()
		var instance_index := 0
		for item_index: Variant in items:
			var item := prepared[int(item_index)] as Dictionary
			multimesh.set_instance_transform(instance_index, item["transform"] as Transform3D)
			if (item["material_signature"] as String) != (prepared[int(items[0])]["material_signature"] as String):
				material_conflicts += 1
			if _has_lod_mesh(item["node"] as MeshInstance3D, level):
				lod_applied += 1
			instance_index += 1
		var node := MultiMeshInstance3D.new()
		node.name = "%s%d" % [BATCH_NODE_PREFIX, int(row.get("batch", batch_nodes_built))]
		node.multimesh = multimesh
		# MultiMeshInstance3D has no per-surface overrides: the batch carries
		# the first item's override material, and the per-item difference is
		# counted in `material_conflicts` (never silently claimed identical).
		node.material_override = source.material_override
		node.set_meta("batch_family", str(row.get("family", "")))
		node.set_meta("batch_lod_level", level)
		node.set_meta("batch_index", int(row.get("batch", 0)))
		node.set_meta("batch_instances", items.size())
		node.set_meta("batch_provenance", "native")
		parent.add_child(node)
		batch_nodes.append(node)
		batch_nodes_built += 1
		multimesh_instances += items.size()
		if hide_sources:
			for item_index: Variant in items:
				var item_node: MeshInstance3D = prepared[int(item_index)]["node"]
				if item_node.visible:
					item_node.visible = false
					hidden_sources += 1

	# 5. The decode/plan cross-check: the worker's LOD levels must match the
	#    authoritative plan for every planned item (0 on the healthy path).
	var decode_mismatches := 0
	for index in range(decoded_levels.size()):
		if planned_levels.has(index) and int(decoded_levels[index]) != int(planned_levels[index]):
			decode_mismatches += 1

	var simulation_hash_after := -1
	var simulation_hash_unchanged := true
	if bridge != null and bridge.has_method("state_hash"):
		simulation_hash_after = int(bridge.state_hash())
		simulation_hash_unchanged = simulation_hash_after == simulation_hash_before

	var families_report: Array = plan.get("families", [])
	if families_report.is_empty():
		families_report = _family_rows(groups)
	var lod_bands: Array = [
		NATIVE_LOD_NEAR_METERS * lod_distance_scale,
		NATIVE_LOD_FAR_METERS * lod_distance_scale,
	]
	var budget_report := {
		"max_instances_per_batch": max_instances,
		"max_batches": max_batches,
	}
	var census := {
		"source_nodes": prepared.size(),
		"batch_nodes": batch_nodes_built,
		"individual_groups": individual_groups,
		"hidden_sources": hidden_sources,
		"multimesh_instances": multimesh_instances,
	}
	var report := {
		"disposition": str(plan.get("disposition", "ok")),
		"reason": str(plan.get("reason", "")),
		"source_nodes": prepared.size(),
		"families": families_report,
		"groups": groups,
		"batch_count": int(plan.get("batch_count", 0)),
		"batched_instances": int(plan.get("batched_instances", 0)),
		"single_instances": int(plan.get("single_instances", 0)),
		"flushed_batches": int(plan.get("flushed_batches", 0)),
		"dropped_batches": int(plan.get("dropped_batches", 0)),
		"dropped_instances": int(plan.get("dropped_instances", 0)),
		"lod_bands": lod_bands,
		"lod_threshold_provenance": "native",
		"budget": budget_report,
		"decode_worker": bool(decoded.get("worker", false)),
		"decode_mismatches": decode_mismatches,
		"lod_applied_instances": lod_applied,
		"material_conflicts": material_conflicts,
		"attach_order": attach_order,
		"plan_hash": int(plan.get("plan_hash", 0)),
		"simulation_hash_before": simulation_hash_before,
		"simulation_hash_after": simulation_hash_after,
		"simulation_hash_unchanged": simulation_hash_unchanged,
		"node_census": census,
	}
	last_report = report
	return report


## The node's transform relative to the batch parent (global when both are in
## the tree), or its local transform for a detached node (a detached node's
## global transform is an engine error and identity).
func _relative_transform(node: Node3D, parent_transform: Transform3D) -> Transform3D:
	if node.is_inside_tree():
		return parent_transform.affine_inverse() * node.global_transform
	return node.transform


func _world_position(node: Node3D) -> Vector3:
	return node.global_position if node.is_inside_tree() else node.position


## The shared-mesh family key: explicit metadata first, then the world
## assembler's `.rbm` reference, then the mesh resource path. A node with none
## of those gets a per-call unique key (never batched, order-independent).
func _family_key(node: MeshInstance3D, unique: int) -> String:
	if node.has_meta("batch_family"):
		return "family:%s" % str(node.get_meta("batch_family"))
	if node.has_meta("rbm_reference"):
		return "rbm:%s" % str(node.get_meta("rbm_reference"))
	if node.mesh != null and not node.mesh.resource_path.is_empty():
		return "mesh:%s" % node.mesh.resource_path
	return "unique:%d" % unique


## The decoded `.lod` chain length the asset exposes (>= 1; a `lod_meshes`
## array wins over the numeric `lod_levels` metadata).
func _lod_levels(node: MeshInstance3D) -> int:
	var chain: Variant = node.get_meta("lod_meshes", [])
	if chain is Array and not (chain as Array).is_empty():
		return (chain as Array).size()
	return maxi(int(node.get_meta("lod_levels", 1)), 1)


## The mesh for one LOD level: the decoded chain's mesh when the producer
## supplied it, else the node's base mesh (labelled by the report counters).
func _mesh_for(node: MeshInstance3D, level: int) -> Mesh:
	var chain: Variant = node.get_meta("lod_meshes", [])
	if chain is Array:
		var levels := chain as Array
		if level >= 0 and level < levels.size() and levels[level] is Mesh:
			return levels[level] as Mesh
	return node.mesh


func _has_lod_mesh(node: MeshInstance3D, level: int) -> bool:
	var chain: Variant = node.get_meta("lod_meshes", [])
	return chain is Array and level >= 0 and level < (chain as Array).size()


## The material identity of one prop (override + every surface material). Used
## only to COUNT conflicts inside a family; never part of the family key.
func _material_signature(node: MeshInstance3D) -> String:
	var parts := PackedStringArray()
	parts.append(_material_key(node.material_override))
	for surface in range(node.get_surface_override_material_count()):
		parts.append(_material_key(node.get_surface_override_material(surface)))
	if node.mesh != null:
		for surface in range(node.mesh.get_surface_count()):
			parts.append(_material_key(node.mesh.surface_get_material(surface)))
	return "|".join(parts)


func _material_key(material: Material) -> String:
	if material == null:
		return "-"
	if not material.resource_path.is_empty():
		return material.resource_path
	return "%s:%d" % [material.get_class(), material.get_instance_id()]


## Decodes the LOD level of every item. Async mode runs the pure arithmetic on
## WorkerThreadPool (one task over plain arrays prepared on the main thread;
## no Godot object is touched there) and returns the identical result the
## synchronous loop produces. Returns {lod_levels: Array[int], worker: bool}.
func _decode_lod_levels(chain_lengths: PackedInt32Array, distances: PackedFloat32Array,
		async_decode: bool) -> Dictionary:
	var sink := LodDecodeSink.new()
	sink.levels.resize(chain_lengths.size())
	var worker := false
	if async_decode and chain_lengths.size() > 0:
		var decode := func() -> void:
			for index in range(chain_lengths.size()):
				sink.store(index, _band_level(chain_lengths[index], distances[index]))
		var task_id := WorkerThreadPool.add_task(decode, false, "prop-batch-decode")
		if task_id >= 0:
			WorkerThreadPool.wait_for_task_completion(task_id)
			worker = true
	if not worker:
		for index in range(chain_lengths.size()):
			sink.store(index, _band_level(chain_lengths[index], distances[index]))
	return {"lod_levels": sink.levels, "worker": worker}


## The native band arithmetic for one item (shared by the worker and the
## synchronous loop; constants only, so it is safe off-thread).
func _band_level(lod_levels: int, distance: float) -> int:
	var levels := maxi(lod_levels, 1)
	var band := 0
	if distance > NATIVE_LOD_FAR_METERS:
		band = 2
	elif distance > NATIVE_LOD_NEAR_METERS:
		band = 1
	return mini(band, levels - 1)


## The native LOD band selection (mirror of jc_prop_lod_level_index).
func _native_lod_level(lod_levels: int, distance: float) -> int:
	return _band_level(lod_levels, distance)


## Calls the authoritative C++ plan through the bridge when it is available,
## else the documented GDScript mirror.
func _plan(families: PackedStringArray, chain_lengths: PackedInt32Array,
		distances: PackedFloat32Array, max_instances: int, max_batches: int,
		bridge: Object) -> Dictionary:
	if bridge != null and bridge.has_method("prop_batch_plan_report"):
		return bridge.prop_batch_plan_report(
			families, chain_lengths, distances, max_instances, max_batches
		)
	return _plan_local(families, chain_lengths, distances, max_instances, max_batches)


## The no-extension mirror of jc_plan_prop_batches (same first-seen key order,
## same budget flush rule, same deterministic digest). Kept in lockstep with
## the C++ seam; the extension test compares the two plans group by group.
func _plan_local(families: PackedStringArray, chain_lengths: PackedInt32Array,
		distances: PackedFloat32Array, max_instances: int, max_batches: int) -> Dictionary:
	var limit := maxi(max_instances, 1)
	var keys: Array = []
	var keyed: Array = []
	# family -> {lod level -> key index}: a collision-free lookup (no string
	# key concatenation), while `keys` keeps the first-seen order.
	var lookup: Dictionary = {}
	for index in range(families.size()):
		var lod := _native_lod_level(chain_lengths[index], distances[index])
		var family := families[index]
		if not lookup.has(family):
			lookup[family] = {}
		var by_lod: Dictionary = lookup[family]
		if not by_lod.has(lod):
			by_lod[lod] = keyed.size()
			keys.append({"family": family, "lod_level": lod})
			keyed.append([])
		var bucket: Array = keyed[int(by_lod[lod])]
		bucket.append(index)
		keyed[int(by_lod[lod])] = bucket
	var groups: Array = []
	var batch_count := 0
	var batched := 0
	var single := 0
	var flushed := 0
	var dropped_batches := 0
	var dropped_instances := 0
	for key_index in range(keys.size()):
		var indices: Array = keyed[key_index]
		var begin := 0
		while begin < indices.size():
			var remaining := indices.size() - begin
			if max_batches > 0 and batch_count >= max_batches:
				dropped_batches += int((remaining + limit - 1) / limit)
				dropped_instances += remaining
				break
			var end := mini(begin + limit, indices.size())
			var chunk: Array = indices.slice(begin, end)
			groups.append({
				"family": keys[key_index]["family"],
				"lod_level": keys[key_index]["lod_level"],
				"batch": batch_count,
				"instances": chunk.size(),
				"first_item": chunk[0],
				"items": chunk,
			})
			batch_count += 1
			if chunk.size() >= 2:
				batched += chunk.size()
			else:
				single += 1
			if end < indices.size():
				flushed += 1
			begin = end
	var hash := FNV_OFFSET_BASIS
	for group: Variant in groups:
		var row := group as Dictionary
		hash = _fnv_mix_string(hash, str(row.get("family", "")))
		hash = _fnv_mix_u32(hash, int(row.get("lod_level", 0)))
		hash = _fnv_mix_u32(hash, int(row.get("batch", 0)))
		for item_index: Variant in row.get("items", []):
			hash = _fnv_mix_u32(hash, int(item_index))
	return {
		"disposition": "ok",
		"reason": "",
		"families": _family_rows(groups),
		"groups": groups,
		"batch_count": batch_count,
		"batched_instances": batched,
		"single_instances": single,
		"flushed_batches": flushed,
		"dropped_batches": dropped_batches,
		"dropped_instances": dropped_instances,
		"plan_hash": hash,
	}


## Aggregates the plan's batches into per-family rows (first-seen order).
func _family_rows(groups: Array) -> Array:
	var rows: Array = []
	var index_by_family: Dictionary = {}
	for group: Variant in groups:
		var row := group as Dictionary
		var family := str(row.get("family", ""))
		var level := int(row.get("lod_level", 0))
		if not index_by_family.has(family):
			index_by_family[family] = rows.size()
			rows.append({"family": family, "instances": 0, "batches": 0, "lod_levels": []})
		var family_row: Dictionary = rows[int(index_by_family[family])]
		family_row["instances"] = int(family_row["instances"]) + int(row.get("instances", 0))
		family_row["batches"] = int(family_row["batches"]) + 1
		var levels: Array = family_row["lod_levels"]
		if not levels.has(level):
			levels.append(level)
		family_row["lod_levels"] = levels
		rows[int(index_by_family[family])] = family_row
	return rows


func _fnv_mix_u32(hash: int, value: int) -> int:
	for shift in [0, 8, 16, 24]:
		hash ^= (value >> shift) & 0xff
		hash *= FNV_PRIME
	return hash


func _fnv_mix_string(hash: int, text: String) -> int:
	for byte: int in text.to_utf8_buffer():
		hash ^= byte
		hash *= FNV_PRIME
	return hash
