extends "res://tests/test_case.gd"

## Tests for the W2.1 material system (docs/playability-plan.md W2.1;
## docs/decoding-reference.md sections 5.3/5.7): the 17-shader library still
## parses (CRITICAL acceptance), the family -> shader mapping table is
## complete and typo-free, the JCMaterialBuilder shapes are right and the
## JCGameContent record-id lookup answers gracefully. Synthetic only — no
## install root, no corpus, no wall clock.
##
## The suite needs the native extension (ClassDB classes JCMaterialBuilder /
## JCGameBridge / JCGameContent). When it is not loaded (a bare CI checkout),
## every test returns early: the pure-GDScript skeleton stays testable
## without the binary (run_tests.gd contract).

const JCShaderLibrary = preload("res://scripts/shader_library.gd")

## The families docs/decoding-reference.md section 5.7 leaves without a
## shader translation among the 17 gdshader files (labelled fallback).
const FALLBACK_FAMILIES: Array[String] = [
	"Road", "VegetationTex1", "VegetationFoliageBillboard", "Halo", "Movie",
]

## Env-cube families (section 5.7: record 4021725589 shared by Window PS59 s1,
## Chrome PS49 s2 and FacadeBump s2; Facade/FacadeVertexColors mix the cube).
const ENV_CUBE_FAMILIES: Array[String] = [
	"Facade", "FacadeBump", "FacadeVertexColors", "FacadeVertexColorsBump", "Window", "Chrome",
]


func _builder_or_skip():
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return null
	return ClassDB.instantiate("JCMaterialBuilder")


func _bridge_or_skip():
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge")


func _plan_or_skip() -> Dictionary:
	var bridge = _bridge_or_skip()
	if bridge == null:
		return {}
	return bridge.material_plan()


func test_shader_library_still_parses() -> void:
	begin_test("test_shader_library_still_parses")
	# CRITICAL: the 17 M13 shaders must stay green (W2.1 acceptance:
	# "shader parse still 17/17").
	expect_eq(JCShaderLibrary.SHADERS.size(), 17, "shader library size")
	var failed: Array = JCShaderLibrary.failures()
	expect_true(failed.is_empty(), "shader library failures: %s" % [failed])
	# Every shader the mapping table names loads from the library (no typos):
	# the plan's shader paths are a subset of the library paths and each one
	# parses with a non-empty uniform list.
	var plan: Dictionary = _plan_or_skip()
	if plan.is_empty():
		return
	var families: Dictionary = plan.get("families", {})
	for family: String in families:
		var row: Dictionary = families[family]
		var shader_path: String = row.get("shader", "")
		if shader_path.is_empty():
			continue
		expect_true(JCShaderLibrary.SHADERS.has(shader_path),
			"mapped shader not in the library: %s (%s)" % [shader_path, family])
		var resource: Resource = load(shader_path)
		expect_true(resource is Shader, "shader failed to load: %s" % shader_path)
		if resource is Shader:
			expect_false((resource as Shader).get_shader_uniform_list().is_empty(),
				"shader has no uniforms: %s" % shader_path)


func test_material_plan_shape() -> void:
	begin_test("test_material_plan_shape")
	var plan: Dictionary = _plan_or_skip()
	if plan.is_empty():
		return
	# Shape: families / fallback_families / family_count / mapped_count / hash.
	for key: String in ["families", "fallback_families", "family_count", "mapped_count", "hash"]:
		expect_true(plan.has(key), "plan key missing: %s" % key)
	var families: Dictionary = plan.get("families", {})
	expect_eq(families.size(), int(plan.get("family_count", -1)), "family_count matches table")
	# One row per family with the documented keys.
	for family: String in families:
		var row: Dictionary = families[family]
		for key: String in ["shader", "blend_policy", "blend_provenance", "cutoff",
				"vertex_color_flags", "env_cube", "normal_slot", "provenance", "note"]:
			expect_true(row.has(key), "row %s key missing: %s" % [family, key])
		var flags: Dictionary = row.get("vertex_color_flags", {})
		for flag: String in ["color0", "color1", "color3", "basis"]:
			expect_true(flags.has(flag), "row %s flag missing: %s" % [family, flag])
		expect_true(["opaque", "alpha_test", "alpha_blend", "additive"].has(
			row.get("blend_policy", "")), "row %s blend_policy: %s" % [family, row.get("blend_policy")])
		expect_true(["decoded", "native", "fallback", "unknown"].has(
			row.get("provenance", "")), "row %s provenance: %s" % [family, row.get("provenance")])
	# Fallback rows: exactly the section 5.7 shader-less families.
	var fallbacks: Array = plan.get("fallback_families", [])
	for name: String in FALLBACK_FAMILIES:
		expect_true(fallbacks.has(name), "fallback family missing: %s" % name)
		expect_eq(families[name].get("shader", "x"), "", "fallback shader not empty: %s" % name)
	expect_eq(fallbacks.size(), FALLBACK_FAMILIES.size(), "fallback count")
	# Determinism: the same table hashes the same twice.
	var again: Dictionary = _bridge_or_skip().material_plan()
	expect_eq(again.get("hash", -1), plan.get("hash", -2), "plan hash determinism")


func test_material_plan_pins() -> void:
	begin_test("test_material_plan_pins")
	var plan: Dictionary = _plan_or_skip()
	if plan.is_empty():
		return
	var families: Dictionary = plan.get("families", {})
	# Section 5.7 pins (decoded where the docs state the mode).
	expect_eq(families["Diffuse"].get("shader", ""), "res://shaders/jc_diffuse.gdshader",
		"Diffuse shader")
	expect_eq(families["Diffuse"].get("blend_policy", ""), "opaque", "Diffuse blend")
	expect_eq(families["DiffuseAlpha"].get("shader", ""), "res://shaders/jc_diffuse.gdshader",
		"DiffuseAlpha shader")
	expect_eq(families["DiffuseAlpha"].get("blend_policy", ""), "alpha_test", "DiffuseAlpha blend")
	expect_eq(families["DiffuseAlpha"].get("blend_provenance", ""), "decoded",
		"DiffuseAlpha blend provenance")
	expect_true(is_equal_approx(float(families["DiffuseAlpha"].get("cutoff", 0.0)), 0.5),
		"DiffuseAlpha cutoff 0.5")
	expect_eq(families["DecalFaction"].get("blend_policy", ""), "alpha_blend",
		"DecalFaction blend")
	expect_eq(families["DecalFaction"].get("blend_provenance", ""), "decoded",
		"DecalFaction blend provenance")
	expect_eq(families["FactionDecal"].get("blend_provenance", ""), "decoded",
		"FactionDecal blend provenance")
	expect_eq(families["AdditiveAlpha"].get("blend_policy", ""), "additive", "AdditiveAlpha blend")
	expect_eq(families["FacadeBump"].get("shader", ""), "res://shaders/jc_facade_bump.gdshader",
		"FacadeBump shader")
	expect_eq(families["Window"].get("shader", ""), "res://shaders/jc_window.gdshader",
		"Window shader")
	expect_eq(families["Chrome"].get("shader", ""), "res://shaders/jc_chrome.gdshader",
		"Chrome shader")
	expect_eq(families["WaterSurface"].get("shader", ""), "res://shaders/jc_water.gdshader",
		"WaterSurface shader")
	expect_eq(families["*Skinned*"].get("shader", ""), "res://shaders/jc_skinned.gdshader",
		"Skinned shader")
	# Env cube families (section 5.7 record 4021725589).
	for family: String in ENV_CUBE_FAMILIES:
		expect_true(bool(families[family].get("env_cube", false)),
			"env cube family: %s" % family)
	expect_false(bool(families["Diffuse"].get("env_cube", true)), "Diffuse has no env cube")
	# Vertex-colour flags (sections 2.1/5.7).
	expect_true(bool(families["DiffuseVertexColors"].get("vertex_color_flags", {}).get("color0")),
		"DiffuseVertexColors color0")
	expect_true(bool(families["FacadeVertexColorsBump"].get("vertex_color_flags", {}).get("color3")),
		"FacadeVertexColorsBump color3")
	expect_true(bool(families["FacadeBump"].get("vertex_color_flags", {}).get("basis")),
		"FacadeBump basis")
	# Normal slots (section 5.7: FacadeBump s3, DiffuseBump/VegetationBump slot1).
	expect_eq(int(families["FacadeBump"].get("normal_slot", -2)), 3, "FacadeBump normal slot")
	expect_eq(int(families["DiffuseBump"].get("normal_slot", -2)), 1, "DiffuseBump normal slot")
	# Fallback labelling: native provenance, non-empty note.
	for name: String in FALLBACK_FAMILIES:
		expect_eq(families[name].get("provenance", ""), "native",
			"fallback provenance: %s" % name)
		expect_not_empty(families[name].get("note", ""), "fallback note: %s" % name)


func test_builder_shapes() -> void:
	begin_test("test_builder_shapes")
	var builder = _builder_or_skip()
	if builder == null:
		return
	# A mapped family materializes a ShaderMaterial with the right shader.
	var built: Dictionary = builder.build_shader_material("Diffuse", null, false, null, null)
	expect_true(bool(built.get("built", false)), "Diffuse built: %s" % [built.get("reason", "")])
	expect_eq(built.get("kind", ""), "shader", "Diffuse kind")
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "Diffuse material type")
	if material is ShaderMaterial:
		var shader: Shader = (material as ShaderMaterial).get_shader()
		expect_eq(shader.resource_path, "res://shaders/jc_diffuse.gdshader",
			"Diffuse shader path")
		expect_eq((material as ShaderMaterial).get_meta("blend_policy"), "opaque",
			"Diffuse blend meta")
		expect_eq((material as ShaderMaterial).get_meta("material_provenance"), "decoded",
			"Diffuse material provenance meta")
	# DiffuseAlpha sets the in-shader cutoff (jc_diffuse use_alpha_cutoff).
	var alpha_built: Dictionary = builder.build_shader_material("DiffuseAlpha", null, false,
			null, null)
	expect_true(bool(alpha_built.get("built", false)), "DiffuseAlpha built")
	if alpha_built.get("material") is ShaderMaterial:
		var alpha_material: ShaderMaterial = alpha_built.get("material")
		expect_true(is_equal_approx(float(alpha_material.get_shader_parameter("use_alpha_cutoff")),
				1.0), "DiffuseAlpha use_alpha_cutoff")
		expect_true(is_equal_approx(float(alpha_material.get_shader_parameter("alpha_cutoff")),
				0.5), "DiffuseAlpha alpha_cutoff")
	# Env-cube families report the missing cube (not supplied) instead of crashing.
	var facade_built: Dictionary = builder.build_shader_material("FacadeBump", null, false,
			null, null)
	expect_true(bool(facade_built.get("built", false)), "FacadeBump built")
	var facade_notes: Array = facade_built.get("notes", [])
	var found_env_note := false
	for note: String in facade_notes:
		if note.find("env cube") >= 0:
			found_env_note = true
	expect_true(found_env_note, "FacadeBump env cube note: %s" % [facade_notes])
	# An unmapped family keeps the StandardMaterial3D fallback (built=false).
	var road: Dictionary = builder.build_shader_material("Road", null, false, null, null)
	expect_false(bool(road.get("built", true)), "Road not built")
	expect_eq(road.get("kind", ""), "standard", "Road kind")
	expect_not_empty(road.get("reason", ""), "Road reason")
	# An unrecognised name never crashes: generic fallback row.
	var unknown: Dictionary = builder.build_shader_material("NotARealFamily", null, false,
			null, null)
	expect_false(bool(unknown.get("built", true)), "unknown not built")
	expect_eq(unknown.get("family", ""), "*", "unknown family")
	# A missing diffuse stands the diagnostic checker in (fallback provenance).
	var missing: Dictionary = builder.build_shader_material("Diffuse", null, true, null, null)
	expect_true(bool(missing.get("built", false)), "missing-texture built")
	if missing.get("material") is ShaderMaterial:
		var sampler: Variant = (missing.get("material") as ShaderMaterial) \
				.get_shader_parameter("texture_diffuse")
		expect_true(sampler is Texture2D, "missing-texture checker assigned")
		if sampler is Texture2D:
			expect_eq((sampler as Texture2D).get_width(), 8, "checker width")
			expect_eq((sampler as Texture2D).get_height(), 8, "checker height")


func test_content_record_lookup() -> void:
	begin_test("test_content_record_lookup")
	# The W2.1 narrow record-id lookup (env cube record 4021725589 has no
	# entry name): graceful shapes while the service is not open.
	if not ClassDB.class_exists("JCGameContent"):
		return
	var content = ClassDB.instantiate("JCGameContent")
	# A negative id is a structured invalid_argument error.
	var negative: Dictionary = content.resolve_record(-1)
	expect_eq(negative.get("disposition", ""), "error", "negative id disposition")
	if negative.get("error") is Dictionary:
		expect_eq((negative.get("error") as Dictionary).get("code", ""), "invalid_argument",
			"negative id error code")
	# The env cube id while not open: a structured not-open error, never a crash.
	var not_open: Dictionary = content.resolve_record(4021725589)
	expect_eq(not_open.get("disposition", ""), "error", "not-open disposition")
	expect_not_empty((not_open.get("error") as Dictionary).get("reason", ""),
		"not-open reason")
