extends "res://tests/test_case.gd"

## Tests for the W2.6 vegetation frontend (docs/playability-plan.md W2.6;
## docs/decoding-reference.md sections 5.7/5.8): the vegetation material
## builder (declared uniforms only), the vegetation material report and the
## MultiMesh instancing layer built from a synthetic plan (one node per type,
## distance visibility, per-type card mesh UVs, labelled fallbacks, clear).
## Synthetic only - no install root, no corpus, no wall clock.
##
## The suite needs the native extension (ClassDB classes JCMaterialBuilder /
## JCTextureBridge). When it is not loaded (a bare CI checkout), every test
## returns early: the pure-GDScript skeleton stays testable without the
## binary (run_tests.gd contract).

const JCVegetationLayer = preload("res://scripts/vegetation_layer.gd")


func _builder_or_skip():
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return null
	return ClassDB.instantiate("JCMaterialBuilder")


func _atlas() -> Texture2D:
	var image := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.25, 0.75, 0.5, 1.0))
	return ImageTexture.create_from_image(image)


func _plan() -> Dictionary:
	return {
		"hash": 1234,
		"types": [
			{
				"index": 0,
				"name": "palm_tree_1",
				"lod": "palm_tree_1.lod",
				"radius": 3.0,
				"point_sprite": [0.0, 0.0, 0.25, 0.25],
			},
		],
		"grass_types": [
			{
				"index": 0,
				"name": "grass_0",
				"rect": [0.0, 0.0, 0.5, 0.5],
				"width": 1.0,
				"height": 0.5,
			},
		],
		"cards": [
			{
				"type_index": 0,
				"uv_rect": [0.0, 0.0, 0.25, 0.25],
				"radius": 3.0,
				"rect_fallback": false,
				"count": 2,
			},
		],
		# Stride 6: type_index, x, y, z, yaw, scale.
		"tree_transforms": PackedFloat32Array([
			0.0, 1.0, 80.0, 2.0, 0.0, 1.0,
			0.0, 3.0, 80.0, 4.0, 1.0, 1.0,
		]),
		"grass_transforms": PackedFloat32Array([0.0, 5.0, 80.0, 6.0, 0.0, 1.0]),
		"lod_rules": [
			{"kind": "tree", "end_m": 1000.0},
			{"kind": "grass", "end_m": 120.0},
		],
	}


func _provider(_kind: String, _type_name: String) -> Texture2D:
	return _atlas()


func test_vegetation_material_sets_declared_uniforms_only() -> void:
	begin_test("test_vegetation_material_sets_declared_uniforms_only")
	var builder = _builder_or_skip()
	if builder == null:
		return
	var atlas := _atlas()
	var bump: Dictionary = builder.build_vegetation_material(
		"VegetationBump", atlas, null, false, true)
	expect_true(bool(bump.get("built", false)), "VegetationBump material built")
	var bump_material = bump.get("material")
	expect_true(bump_material is ShaderMaterial, "VegetationBump returns a ShaderMaterial")
	if bump_material is ShaderMaterial:
		var shader: Shader = bump_material.get_shader()
		expect_true(shader.resource_path.ends_with("jc_vegetation_bump.gdshader"),
			"bump family uses jc_vegetation_bump")
		expect_eq(bump_material.get_shader_parameter("texture_diffuse"), atlas,
			"texture_diffuse is the resolved atlas")
		expect_true(bump_material.get_shader_parameter("texture_normal") != null,
			"missing normal stands the checker in (declared uniform)")
		expect_true(bump_material.get_shader_parameter("sun_to_world") is Vector3,
			"decoded sun direction set on the bump family")
		expect_eq(bump_material.get_shader_parameter("instance_color"),
			Color(1, 1, 1, 1), "instance_color keeps the native white default")

	var tex1a: Dictionary = builder.build_vegetation_material(
		"VegetationTex1A", atlas, null, false, false)
	expect_true(bool(tex1a.get("built", false)), "VegetationTex1A material built")
	var tex1a_material = tex1a.get("material")
	if tex1a_material is ShaderMaterial:
		expect_true(tex1a_material.get_shader().resource_path.ends_with(
			"jc_vegetation_tex1a.gdshader"), "tex1a family uses jc_vegetation_tex1a")
		expect_eq(tex1a_material.get_shader_parameter("light_color"),
			Color(1, 1, 1, 1), "light_color keeps the native white default")

	# The shader-less families answer the labelled fallback, never a crash.
	var billboard: Dictionary = builder.build_vegetation_material(
		"VegetationFoliageBillboard", atlas, null, false, false)
	expect_false(bool(billboard.get("built", false)), "billboard family is a labelled fallback")
	expect_true(String(billboard.get("reason", "")).contains("fallback"),
		"fallback reason is reported")


func test_vegetation_material_report_pins_lists() -> void:
	begin_test("test_vegetation_material_report_pins_lists")
	var builder = _builder_or_skip()
	if builder == null:
		return
	var report: Dictionary = builder.vegetation_material_report()
	var families: Array = report.get("families", [])
	expect_eq(families.size(), 3, "three translated vegetation family rows")
	for family: Variant in families:
		var row: Dictionary = family
		expect_true(not (row.get("declared_uniforms", []) as Array).is_empty(),
			"shader declares uniforms")
		expect_eq((row.get("gaps", []) as Array).size(), 0,
			"every planned uniform is declared by its shader")
	var rules: Array = report.get("lod_rules", [])
	expect_eq(rules.size(), 3, "tree/grass/card LOD rules")
	expect_eq(float(rules[0].get("end_m", 0.0)), 1000.0, "tree draw distance 1,000 m")
	expect_eq(float(rules[1].get("end_m", 0.0)), 120.0, "grass draw distance 120 m")
	var aliases: Array = report.get("fallback_aliases", [])
	expect_eq(aliases.size(), 5, "five shipped hard negatives")
	expect_ne(int(report.get("hash", 0)), 0, "report hash is set")


func test_vegetation_layer_builds_one_multimesh_per_type() -> void:
	begin_test("test_vegetation_layer_builds_one_multimesh_per_type")
	var layer: Node3D = JCVegetationLayer.new()
	var report: Dictionary = layer.build_from_plan(_plan(), Callable(self, "_provider"))
	expect_eq(int(report.get("built_types", 0)), 2, "one tree and one grass node")
	expect_eq(int(report.get("instances", 0)), 3, "two trees + one grass instance")
	expect_eq(layer.get_child_count(), 2, "two MultiMeshInstance3D children")
	var tree: MultiMeshInstance3D = layer.type_nodes.get("Tree:0")
	expect_true(tree != null, "tree type node exists")
	if tree != null:
		expect_true(tree.name.begins_with("VegetationTree_0_"), "tree node name")
		expect_eq(tree.multimesh.instance_count, 2, "tree MultiMesh carries both instances")
		expect_eq(tree.multimesh.transform_format, MultiMesh.TRANSFORM_3D,
			"3D transforms")
		# The dummy headless renderer does not round-trip MultiMesh instance
		# buffers, so the transform values are frontend-verified; the instance
		# count and mesh data below are the headless-checkable structure.
		expect_eq(tree.visibility_range_end, 1000.0, "tree distance visibility")
		expect_true(tree.material_override is ShaderMaterial, "tree shader material")
		if tree.material_override is ShaderMaterial:
			expect_true(tree.material_override.get_shader().resource_path.ends_with(
				"jc_vegetation_tex1a.gdshader"), "cards use jc_vegetation_tex1a")
			expect_true(tree.material_override.get_shader_parameter("texture_diffuse") != null,
				"atlas bound to the declared diffuse uniform")
	var grass: MultiMeshInstance3D = layer.type_nodes.get("Grass:0")
	expect_true(grass != null, "grass type node exists")
	if grass != null:
		expect_eq(grass.visibility_range_end, 120.0, "grass distance visibility")
	layer.clear()
	expect_eq(layer.get_child_count(), 0, "clear frees every node")
	layer.free()


func test_vegetation_layer_reports_unknown_type_and_missing_texture() -> void:
	begin_test("test_vegetation_layer_reports_unknown_type_and_missing_texture")
	var plan := _plan()
	plan["tree_transforms"] = PackedFloat32Array([99.0, 1.0, 80.0, 2.0, 0.0, 1.0])
	plan["grass_transforms"] = PackedFloat32Array()
	var layer: Node3D = JCVegetationLayer.new()
	var report: Dictionary = layer.build_from_plan(plan, Callable(self, "_provider"))
	expect_eq(int(report.get("skipped_types", 0)), 1, "unknown type index is skipped")
	expect_eq(layer.get_child_count(), 0, "nothing is built for an unknown type")

	var fallback_plan := _plan()
	fallback_plan["grass_transforms"] = PackedFloat32Array()
	var fallback: Dictionary = layer.build_from_plan(fallback_plan, Callable())
	expect_eq(int(fallback.get("missing_textures", 0)), 1,
		"no provider reports the missing texture")
	expect_eq(layer.get_child_count(), 1, "the tree type still builds")
	var tree: MultiMeshInstance3D = layer.type_nodes.get("Tree:0")
	expect_true(tree.material_override is ShaderMaterial,
		"missing texture keeps the shader material (checker uniform)")
	layer.clear()
	layer.free()


func test_vegetation_layer_without_extension_keeps_standard_fallback() -> void:
	begin_test("test_vegetation_layer_without_extension_keeps_standard_fallback")
	# The layer is headless-safe by construction: with no texture and no
	# extension classes the material path degrades to the labelled standard
	# material instead of crashing.
	var layer: Node3D = JCVegetationLayer.new()
	var plan := _plan()
	plan["grass_transforms"] = PackedFloat32Array()
	var report: Dictionary = layer.build_from_plan(plan, Callable())
	expect_eq(int(report.get("built_types", 0)), 1, "one type builds")
	expect_true(int(report.get("hash", 0)) == 1234, "plan hash carried")
	layer.clear()
	layer.free()


func test_vegetation_plan_report_requires_boot() -> void:
	begin_test("test_vegetation_plan_report_requires_boot")
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var bridge: Object = ClassDB.instantiate("JCGameBridge")
	expect_true(bridge != null and bridge.has_method("vegetation_plan_report"),
		"JCGameBridge exposes vegetation_plan_report")
	var result: Dictionary = bridge.vegetation_plan_report(0.0, 0.0)
	expect_eq(String(result.get("disposition", "")), "error",
		"unbooted bridge answers the structured error")
	expect_false((result.get("error", {}) as Dictionary).is_empty(),
		"error dictionary carries the reason")
	expect_true(result.has("material_report"), "material report rides every path")
	expect_eq((result.get("tree_transforms", PackedFloat32Array()) as PackedFloat32Array).size(),
		0, "no placement on the error path")
