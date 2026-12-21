extends RefCounted

## W2.5/C2 real-caster collection for the projected shadow mask
## (docs/known-gaps-plan.md C2 `shadows.projected_mask`;
## docs/decoding-reference.md section 5.6).
##
## Contract:
##   Inputs: the mission world root (WorldInstance_* meshes, realized agent and
##   vehicle actors), the followed mask-box centre and the decoded receiver UV
##   rows.
##   Outputs: one deterministic row per surviving caster
##   {kind, source, mesh, world_transform, local_transform}, the per-kind
##   counts, the culled/considered totals and a canonical FNV-1a plan hash.
##   Errors: a missing root or an unclassifiable node is ignored, never thrown.
##
## Provenance (docs/implementation-plan.md 1.3): the caster SOURCES are the
## decoded world-assembly and actor nodes and the light-frustum rule is the
## §5.6 native policy. Classification, ordering, the AABB cull with 1 m slack
## and the squeeze composition are NATIVE wiring; this file never promotes a
## native value to decoded.
##
## The mask box follows the gameplay camera in whole 64 m cells
## (game_root._update_shadow_mask -> JCGameBridge.shadow_follow_centre, the
## decoded §5.6 rule). A caster child rides under the caster root at the box
## centre, so its local origin is world - centre: the same world geometry
## re-projects when the cell moves.

const FNV_OFFSET_BASIS := 1469598103934665603
const FNV_PRIME := 1099511628211

## The decoded §5.6 caster kind list first, then the world-instance source
## kind (the static prop / vegetation-scatter geometry the assembler places).
const KIND_ORDER: Array[String] = [
	"player", "canopy", "vegetation_scatter", "world_instance", "agent", "vehicle",
]

## The light-frustum slack of the native §5.6 policy (metres).
const FRUSTUM_SLACK_M: float = 1.0


## The caster kind of one scene node, or "" when the node casts nothing:
## WorldInstance_* / CgdPlacement_* meshes (world assembler), and realized
## actors whose actor_kind meta is agent or vehicle (spawn bridge).
static func classify(node: Node) -> String:
	if not (node is MeshInstance3D):
		return ""
	if (node as MeshInstance3D).mesh == null:
		return ""
	if String(node.name).begins_with("WorldInstance_"):
		return "world_instance"
	if String(node.name).begins_with("CgdPlacement_"):
		# The `.cgd` placement path is the same assembled static geometry
		# (its composition provenance is labelled native by the assembler).
		return "world_instance"
	var kind := str(node.get_meta("actor_kind", ""))
	if kind == "agent" or kind == "vehicle":
		return kind
	return ""


## Collects the real casters under `root` for one followed box centre.
## Returns {rows, counts, considered, culled, total, kinds, hash, slack_m}.
## Deterministic: tree order is filtered then sorted by (kind rank, source).
static func collect(root: Node, centre: Vector3, receiver: Dictionary) -> Dictionary:
	var rows: Array = []
	var stats: Array = [0, 0]
	if root != null:
		_collect_node(root, root, centre, receiver, rows, stats)
	var considered := int(stats[0])
	var culled := int(stats[1])
	rows.sort_custom(func(a: Dictionary, b: Dictionary) -> bool:
		return _row_less(a, b))
	var counts: Dictionary = {}
	for kind: String in KIND_ORDER:
		counts[kind] = 0
	for row: Dictionary in rows:
		var kind := str(row.get("kind", ""))
		counts[kind] = int(counts.get(kind, 0)) + 1
	var hash := FNV_OFFSET_BASIS
	for row: Dictionary in rows:
		hash = _fnv_mix_string(hash, str(row.get("kind", "")))
		hash = _fnv_mix_string(hash, str(row.get("source", "")))
		var local: Transform3D = row.get("local_transform", Transform3D())
		for column: int in range(3):
			for element: float in local.basis[column]:
				hash = _fnv_mix_float(hash, element)
		hash = _fnv_mix_float(hash, local.origin.x)
		hash = _fnv_mix_float(hash, local.origin.y)
		hash = _fnv_mix_float(hash, local.origin.z)
	return {
		"rows": rows,
		"counts": counts,
		"considered": considered,
		"culled": culled,
		"total": rows.size(),
		"kinds": KIND_ORDER.duplicate(),
		"hash": hash,
		"slack_m": FRUSTUM_SLACK_M,
	}


## Recursive walk: classifies one node, culls its world AABB against the
## decoded receiver rows (+ slack) and appends the surviving row. The mutable
## stats array carries [considered, culled] back to the caller.
static func _collect_node(node: Node, root: Node, centre: Vector3,
		receiver: Dictionary, rows: Array, stats: Array) -> void:
	var kind := classify(node)
	if not kind.is_empty():
		stats[0] = int(stats[0]) + 1
		var instance := node as MeshInstance3D
		var world := instance.global_transform
		var world_aabb := _transformed_aabb(world, instance.get_aabb())
		if _frustum_overlaps(world_aabb, receiver):
			var source := str(node.name)
			if root.is_inside_tree() and node.is_inside_tree():
				source = str(root.get_path_to(node))
			# The caster root carries (squeeze, centre): a child at
			# (world basis, world origin - centre) re-projects exactly.
			var local := Transform3D(world.basis, world.origin - centre)
			rows.append({
				"kind": kind,
				"source": source,
				"sequence": rows.size(),
				"mesh": instance.mesh,
				"world_transform": world,
				"local_transform": local,
				"aabb": world_aabb,
			})
		else:
			stats[1] = int(stats[1]) + 1
	for child: Node in node.get_children():
		_collect_node(child, root, centre, receiver, rows, stats)


## The world AABB of a local AABB under one transform (8 corners, exact).
static func _transformed_aabb(transform: Transform3D, aabb: AABB) -> AABB:
	var result := AABB(transform * aabb.get_endpoint(0), Vector3.ZERO)
	for index: int in range(1, 8):
		result = result.expand(transform * aabb.get_endpoint(index))
	return result


## Native §5.6 policy: transformed AABB vs the decoded receiver projection
## with 1 m slack. `row_lengths` are 1/extent, so slack in row units is
## slack_metres * row length. No receiver depth compare is involved.
static func _frustum_overlaps(aabb: AABB, receiver: Dictionary) -> bool:
	var rows: Array = receiver.get("rows", [])
	var lengths: Array = receiver.get("row_lengths", [])
	if rows.size() != 3:
		# No decoded rows: never cull on a guess.
		return true
	var u_row := _vector4(rows[0])
	var v_row := _vector4(rows[1])
	var d_row := _vector4(rows[2])
	var slack_u := FRUSTUM_SLACK_M * absf(_float_at(lengths, 0))
	var slack_v := FRUSTUM_SLACK_M * absf(_float_at(lengths, 1))
	var slack_d := FRUSTUM_SLACK_M * absf(_float_at(lengths, 2))
	var min_u := INF
	var max_u := -INF
	var min_v := INF
	var max_v := -INF
	var min_d := INF
	var max_d := -INF
	for index: int in range(8):
		var point := aabb.get_endpoint(index)
		var homogeneous := Vector4(point.x, point.y, point.z, 1.0)
		var u := u_row.dot(homogeneous)
		var v := v_row.dot(homogeneous)
		var d := d_row.dot(homogeneous)
		min_u = minf(min_u, u)
		max_u = maxf(max_u, u)
		min_v = minf(min_v, v)
		max_v = maxf(max_v, v)
		min_d = minf(min_d, d)
		max_d = maxf(max_d, d)
	return (max_u >= -slack_u and min_u <= 1.0 + slack_u
		and max_v >= -slack_v and min_v <= 1.0 + slack_v
		and max_d >= -slack_d and min_d <= 1.0 + slack_d)


## Deterministic row order: kind rank (decoded list order), then source path.
static func _row_less(a: Dictionary, b: Dictionary) -> bool:
	var rank_a := KIND_ORDER.find(str(a.get("kind", "")))
	var rank_b := KIND_ORDER.find(str(b.get("kind", "")))
	if rank_a != rank_b:
		return rank_a < rank_b
	var path_a := str(a.get("source", ""))
	var path_b := str(b.get("source", ""))
	if path_a != path_b:
		return path_a < path_b
	return int(a.get("sequence", 0)) < int(b.get("sequence", 0))


static func _vector4(values: Array) -> Vector4:
	if values.size() != 4:
		return Vector4.ZERO
	return Vector4(float(values[0]), float(values[1]), float(values[2]), float(values[3]))


static func _float_at(values: Array, index: int) -> float:
	return float(values[index]) if index < values.size() else 0.0


static func _fnv_mix_float(hash: int, value: float) -> int:
	for byte: int in PackedFloat64Array([value]).to_byte_array():
		hash ^= byte
		hash *= FNV_PRIME
	return hash


static func _fnv_mix_string(hash: int, text: String) -> int:
	for byte: int in text.to_utf8_buffer():
		hash ^= byte
		hash *= FNV_PRIME
	return hash
