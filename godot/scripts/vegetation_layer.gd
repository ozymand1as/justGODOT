extends Node3D

## W2.6 vegetation instancing layer (docs/playability-plan.md W2.6).
##
## Consumes the vegetation plan Dictionary built by
## JCGameBridge.vegetation_plan_report() (the pure scatter in
## src/extension/vegetation_plan.{hpp,cpp}) and creates one
## MultiMeshInstance3D per vegetation type (the documented performance shape:
## one draw per type, not per plant). Tree points are CPU-expanded cards
## (two crossed quads) carrying the type's decoded TreePoint rectangle; grass
## clumps are crossed quads carrying the GrassTypes atlas rectangle.
##
## Materials: JCMaterialBuilder.build_vegetation_material() maps the card
## family into jc_vegetation_tex1a.gdshader (declared uniforms only; the
## billboard VS is unknown, so the nearest translated vegetation family is a
## labelled native choice, never a decoded one). Missing textures stand the
## diagnostic checker in; an unbuildable material keeps a labelled
## StandardMaterial3D fallback.
##
## Distance visibility: MultiMeshInstance3D.visibility_range_end follows the
## native LOD rules in the plan (trees 1,000 m, grass 120 m; the original
## switch distances are not decoded). Headless-safe: creates nodes/resources
## only, never touches the viewport or the renderer.

const TREE_CARD_FAMILY := "VegetationTex1A"

## One MultiMeshInstance3D per built type plus the per-type counts.
var type_nodes: Dictionary = {}
## The last build report (deterministic; no wall clock).
var last_report: Dictionary = {}


## Frees every built node. Safe to call repeatedly.
func clear() -> void:
	for key: Variant in type_nodes.keys():
		var node: Node = type_nodes[key]
		if is_instance_valid(node):
			if node.get_parent() == self:
				remove_child(node)
			node.free()
	type_nodes.clear()


## Builds the layer from one plan Dictionary.
##
## texture_provider is an optional Callable(kind: String, type_name: String) ->
## Texture2D used to resolve the atlas for each type. When it returns null the
## diagnostic missing texture stands in (labelled fallback, never original
## art). Returns the report Dictionary:
##   built_types, instances, skipped_types, missing_textures,
##   material_fallbacks, tree_lod_m, grass_lod_m, hash.
func build_from_plan(plan: Dictionary, texture_provider: Callable = Callable()) -> Dictionary:
	clear()
	var report: Dictionary = {
		"built_types": 0,
		"instances": 0,
		"skipped_types": 0,
		"missing_textures": 0,
		"material_fallbacks": 0,
		"tree_lod_m": _lod_end(plan, "tree"),
		"grass_lod_m": _lod_end(plan, "grass"),
		"hash": int(plan.get("hash", 0)),
	}
	var tree_groups: Dictionary = _groups(plan.get("tree_transforms", PackedFloat32Array()))
	var grass_groups: Dictionary = _groups(plan.get("grass_transforms", PackedFloat32Array()))
	var types: Array = plan.get("types", [])
	var grass_types: Array = plan.get("grass_types", [])
	var cards_by_type: Dictionary = {}
	for card: Variant in plan.get("cards", []):
		var entry: Dictionary = card
		cards_by_type[int(entry.get("type_index", -1))] = entry

	for type_index: Variant in tree_groups.keys():
		var index := int(type_index)
		if index < 0 or index >= types.size():
			report["skipped_types"] = int(report["skipped_types"]) + 1
			continue
		var type_info: Dictionary = types[index]
		var card: Dictionary = cards_by_type.get(index, {})
		var rect: Array = card.get("uv_rect", [0.0, 0.0, 1.0, 1.0])
		var radius: float = float(card.get("radius", type_info.get("radius", 1.0)))
		var transforms: Array = tree_groups[type_index]
		var resolved := _resolve_texture(
			texture_provider, "tree_point", String(type_info.get("name", "")))
		var result := _build_type(
			"Tree", index, String(type_info.get("name", "")), transforms, rect,
			radius, radius * 2.0, _lod_end(plan, "tree"), resolved[0], resolved[1])
		_absorb(report, result)

	for type_index: Variant in grass_groups.keys():
		var index := int(type_index)
		if index < 0 or index >= grass_types.size():
			report["skipped_types"] = int(report["skipped_types"]) + 1
			continue
		var type_info: Dictionary = grass_types[index]
		var rect: Array = type_info.get("rect", [0.0, 0.0, 1.0, 1.0])
		var half: float = float(type_info.get("width", 1.0)) * 0.5
		var height: float = float(type_info.get("height", 1.0))
		var transforms: Array = grass_groups[type_index]
		var resolved := _resolve_texture(
			texture_provider, "grass", String(type_info.get("name", "")))
		var result := _build_type(
			"Grass", index, String(type_info.get("name", "")), transforms, rect,
			half, height, _lod_end(plan, "grass"), resolved[0], resolved[1])
		_absorb(report, result)

	last_report = report
	return report


## Groups a stride-6 transform stream (type_index, x, y, z, yaw, scale) by type.
func _groups(transforms: PackedFloat32Array) -> Dictionary:
	var groups: Dictionary = {}
	var stride := 6
	var count := transforms.size() / stride
	for i in range(count):
		var base := i * stride
		var type_index := int(transforms[base])
		if not groups.has(type_index):
			groups[type_index] = []
		groups[type_index].append([
			transforms[base + 1], transforms[base + 2], transforms[base + 3],
			transforms[base + 4], transforms[base + 5],
		])
	return groups


func _lod_end(plan: Dictionary, kind: String) -> float:
	for rule: Variant in plan.get("lod_rules", []):
		var entry: Dictionary = rule
		if String(entry.get("kind", "")) == kind:
			return float(entry.get("end_m", 0.0))
	return 0.0


## Builds one MultiMeshInstance3D for one type. Every failure is reported,
## never a crash: a missing material keeps the StandardMaterial3D fallback.
func _build_type(kind: String, type_index: int, type_name: String, transforms: Array,
		rect: Array, half: float, height: float, lod_end: float,
		texture: Texture2D, texture_resolved: bool) -> Dictionary:
	var result: Dictionary = {
		"instance_count": transforms.size(),
		"material_fallback": false,
		"missing_texture": not texture_resolved,
	}
	if transforms.is_empty():
		return result
	var mesh := _card_mesh(rect, half, height)
	if mesh == null:
		return result
	var material_result := _material(texture, texture == null)
	var material: Material = material_result.get("material", null)
	if material == null:
		material = _standard_material(texture)
		result["material_fallback"] = true
	var multimesh := MultiMesh.new()
	multimesh.transform_format = MultiMesh.TRANSFORM_3D
	multimesh.mesh = mesh
	multimesh.instance_count = transforms.size()
	for i in range(transforms.size()):
		var row: Array = transforms[i]
		var basis := Basis(Vector3.UP, float(row[3])).scaled(Vector3.ONE * float(row[4]))
		multimesh.set_instance_transform(
			i, Transform3D(basis, Vector3(float(row[0]), float(row[1]), float(row[2]))))
	var instance := MultiMeshInstance3D.new()
	instance.name = "Vegetation%s_%d_%s" % [kind, type_index, type_name.validate_node_name()]
	instance.multimesh = multimesh
	instance.material_override = material
	if lod_end > 0.0:
		instance.visibility_range_end = lod_end
		instance.visibility_range_end_margin = lod_end * 0.1
		instance.visibility_range_fade_mode = GeometryInstance3D.VISIBILITY_RANGE_FADE_SELF
	var extent := 2.0 * maxf(half, height)
	if "custom_aabb" in instance:
		instance.set("custom_aabb", AABB(Vector3(-extent, -extent, -extent),
			Vector3(extent * 2.0, extent * 2.0, extent * 2.0)))
	add_child(instance)
	type_nodes["%s:%d" % [kind, type_index]] = instance
	return result


## Two crossed vertical quads (front and back faces) with the atlas UVs.
func _card_mesh(rect: Array, half: float, height: float) -> ArrayMesh:
	var u0: float = float(rect[0])
	var v0: float = float(rect[1])
	var u1: float = float(rect[2])
	var v1: float = float(rect[3])
	if u1 <= u0 or v1 <= v0:
		u0 = 0.0
		v0 = 0.0
		u1 = 1.0
		v1 = 1.0
	var vertices := PackedVector3Array()
	var normals := PackedVector3Array()
	var uvs := PackedVector2Array()
	var indices := PackedInt32Array()
	var quad_uv := [Vector2(u0, v1), Vector2(u1, v1), Vector2(u1, v0), Vector2(u0, v0)]
	var planes := [
		[Vector3(-half, 0.0, 0.0), Vector3(half, 0.0, 0.0),
			Vector3(half, height, 0.0), Vector3(-half, height, 0.0)],
		[Vector3(0.0, 0.0, -half), Vector3(0.0, 0.0, half),
			Vector3(0.0, height, half), Vector3(0.0, height, -half)],
	]
	for plane: Array in planes:
		for side in range(2):
			var base := vertices.size()
			for corner in range(4):
				vertices.append(plane[corner])
				normals.append(Vector3.UP)
				uvs.append(quad_uv[corner])
			if side == 0:
				for index in [base, base + 1, base + 2, base, base + 2, base + 3]:
					indices.append(index)
			else:
				for index in [base, base + 2, base + 1, base, base + 3, base + 2]:
					indices.append(index)
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_TEX_UV] = uvs
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _material(texture: Texture2D, missing: bool) -> Dictionary:
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return {"built": false, "material": null}
	var builder: Object = ClassDB.instantiate("JCMaterialBuilder")
	if builder == null:
		return {"built": false, "material": null}
	return builder.build_vegetation_material(TREE_CARD_FAMILY, texture, null, missing, false)


## Labelled fallback when the shader material cannot be built: an alpha-tested
## StandardMaterial3D over the same atlas (never original art).
func _standard_material(texture: Texture2D) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.albedo_texture = texture
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	material.alpha_scissor_threshold = 0.5
	material.cull_mode = BaseMaterial3D.CULL_DISABLED
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	return material


## Returns [Texture2D, resolved]: the provider texture when it resolves, else the
## diagnostic checker with resolved = false (a labelled fallback).
func _resolve_texture(provider: Callable, kind: String, type_name: String) -> Array:
	if provider.is_valid():
		var texture: Variant = provider.call(kind, type_name)
		if texture is Texture2D:
			return [texture, true]
	return [_missing_texture(), false]


func _missing_texture() -> Texture2D:
	if ClassDB.class_exists("JCTextureBridge"):
		var bridge: Object = ClassDB.instantiate("JCTextureBridge")
		if bridge != null:
			return bridge.make_missing_texture()
	return null


func _absorb(report: Dictionary, result: Dictionary) -> void:
	report["built_types"] = int(report["built_types"]) + 1
	report["instances"] = int(report["instances"]) + int(result.get("instance_count", 0))
	if bool(result.get("missing_texture", false)):
		report["missing_textures"] = int(report["missing_textures"]) + 1
	if bool(result.get("material_fallback", false)):
		report["material_fallbacks"] = int(report["material_fallbacks"]) + 1
