extends "res://tests/test_case.gd"

## Tests for the W2.2 terrain rendering (docs/playability-plan.md W2.2;
## docs/decoding-reference.md sections 5.1/5.2/5.3/5.6/5.7/5.10): the terrain
## render report shape + pins (family -> shader, texture slots, UV/COLOR3/
## COLOR4 flags, decoded sun, native sky constants), the JCMaterialBuilder
## terrain material builds (jc_terrain_ps11 / jc_terrain_detail_overlay —
## ShaderMaterials with the mapped shader paths; only declared uniforms are
## ever set) and the deterministic sun setup. Synthetic textures only — no
## install root, no corpus, no wall clock. The corpus census lives in
## tests/cpp/test_streaming_wiring.cpp.
##
## The suite needs the native extension (ClassDB classes JCMaterialBuilder /
## JCGameBridge). When it is not loaded (a bare CI checkout), every test
## returns early: the pure-GDScript skeleton stays testable without the
## binary (run_tests.gd contract).

const TERRAIN_PS11_PATH := "res://shaders/jc_terrain_ps11.gdshader"
const TERRAIN_OVERLAY_PATH := "res://shaders/jc_terrain_detail_overlay.gdshader"

## The §5.2 decoded sun (exact; docs/decoding-reference.md section 5.2).
const SUN_AMBIENT := [0.276105, 0.295636, 0.272198]
const SUN_DIFFUSE := [0.386907, 0.360614, 0.350512]
const SUN_TO_WORLD := [0.293697, 0.813998, 0.501149]

## The §5.3 Layer -> BGRA channel offsets.
const LAYER_CHANNEL_OFFSETS := [2, 1, 0, 3, 6, 5, 4, 7]


func _bridge_or_skip():
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge")


func _builder_or_skip():
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return null
	return ClassDB.instantiate("JCMaterialBuilder")


func _report_or_skip() -> Dictionary:
	var bridge = _bridge_or_skip()
	if bridge == null:
		return {}
	return bridge.terrain_render_report()


func _synthetic_texture() -> ImageTexture:
	var image := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.25, 0.5, 0.75, 1.0))
	return ImageTexture.create_from_image(image)


## Approximate element-wise array comparison (the report carries C++ floats;
## exact equality would fail on the float -> double conversion).
func _arrays_approx(a: Array, b: Array) -> bool:
	if a.size() != b.size():
		return false
	for i: int in range(a.size()):
		if not is_equal_approx(float(a[i]), float(b[i])):
			return false
	return true


func test_terrain_render_report_shape() -> void:
	begin_test("test_terrain_render_report_shape")
	var report: Dictionary = _report_or_skip()
	if report.is_empty():
		return
	for key: String in ["families", "fallback_families", "family_count", "mapped_count",
			"hash", "sun", "layer_channel_offsets", "detail_overlay"]:
		expect_true(report.has(key), "report key missing: %s" % key)
	var families: Dictionary = report.get("families", {})
	expect_eq(families.size(), int(report.get("family_count", -1)), "family_count matches table")
	# One row per family with the documented keys.
	for family: String in families:
		var row: Dictionary = families[family]
		for key: String in ["shader", "blend_policy", "blend_provenance", "provenance", "note",
				"texture_slots", "vertex_color_flags", "constants", "per_chunk_textures",
				"chunk_uv_denominator", "detail_overlay", "uniform_gaps"]:
			expect_true(row.has(key), "row %s key missing: %s" % [family, key])
		var flags: Dictionary = row.get("vertex_color_flags", {})
		expect_true(flags.has("color3"), "row %s flag color3 missing" % family)
		expect_true(flags.has("color4"), "row %s flag color4 missing" % family)
		# No uniform gaps: the two gdshaders declare everything the plan sets.
		var gaps: Array = row.get("uniform_gaps", [])
		expect_true(gaps.is_empty(), "row %s uniform gaps: %s" % [family, gaps])
	# Determinism: the same report hashes the same twice.
	var again: Dictionary = _report_or_skip()
	expect_eq(again.get("hash", -1), report.get("hash", -2), "report hash determinism")


func test_terrain_render_pins() -> void:
	begin_test("test_terrain_render_pins")
	var report: Dictionary = _report_or_skip()
	if report.is_empty():
		return
	var families: Dictionary = report.get("families", {})
	# The two terrain families and their shaders (§5.2 / §5.6).
	expect_eq(families["Terrain"].get("shader", ""), TERRAIN_PS11_PATH, "Terrain shader")
	expect_eq(families["Terrain"].get("blend_policy", ""), "opaque", "Terrain blend")
	expect_eq(families["Terrain"].get("blend_provenance", ""), "decoded", "Terrain blend provenance")
	expect_eq(families["TerrainDetailHighEnd"].get("shader", ""), TERRAIN_OVERLAY_PATH,
		"overlay shader")
	expect_eq(families["TerrainDetailHighEnd"].get("blend_policy", ""), "alpha_blend",
		"overlay blend")
	# Texture slots (§5.2 t0/t1/t3; §5.6 stage0 + mask).
	var terrain_slots: Dictionary = families["Terrain"].get("texture_slots", {})
	expect_eq(terrain_slots.size(), 3, "Terrain slot count")
	expect_eq(terrain_slots["base"].get("source", ""), "chunk_base", "base source")
	expect_eq(int(terrain_slots["detail"].get("record_id", -1)), 3939513569, "detail record")
	expect_true(is_equal_approx(float(terrain_slots["detail"].get("uv_scale", 0.0)), 8.0),
		"detail uv scale 8 (§5.2 oT1 = oT0*8)")
	expect_eq(terrain_slots["weight"].get("source", ""), "chunk_weight", "weight source")
	var overlay_slots: Dictionary = families["TerrainDetailHighEnd"].get("texture_slots", {})
	expect_eq(int(overlay_slots["overlay"].get("record_id", -1)), 1263544629, "overlay record")
	expect_true(is_equal_approx(float(overlay_slots["overlay"].get("uv_scale", 0.0)), 4.0),
		"overlay uv scale 4 (§5.6 t0 = v0*4)")
	# UV (§5.1) + vertex-colour flags (§5.2/§5.6).
	expect_true(bool(families["Terrain"].get("per_chunk_textures", false)), "per-chunk textures")
	expect_true(is_equal_approx(
		float(families["Terrain"].get("chunk_uv_denominator", 0.0)), 512.0),
		"chunk UV denominator 512 (§5.1)")
	var terrain_flags: Dictionary = families["Terrain"].get("vertex_color_flags", {})
	expect_false(bool(terrain_flags.get("color3", true)), "ps_1.1 reads no COLOR3 (§5.2)")
	expect_false(bool(terrain_flags.get("color4", true)), "ps_1.1 reads no COLOR4 (§5.2)")
	var overlay_flags: Dictionary = families["TerrainDetailHighEnd"].get("vertex_color_flags", {})
	expect_true(bool(overlay_flags.get("color3", false)), "overlay COLOR3 (§5.6)")
	expect_true(bool(overlay_flags.get("color4", false)), "overlay COLOR4 (§5.6)")
	# §5.3 layer -> BGRA channel offsets.
	expect_eq(report.get("layer_channel_offsets", []), LAYER_CHANNEL_OFFSETS,
		"layer channel offsets (§5.3)")
	# Decoded sun (§5.2) + native sky (§5.10) + the overlay policy (§5.6).
	var sun: Dictionary = report.get("sun", {})
	expect_true(_arrays_approx(sun.get("terrain", {}).get("ambient", []), SUN_AMBIENT),
		"sun ambient (§5.2)")
	expect_true(_arrays_approx(sun.get("terrain", {}).get("diffuse", []), SUN_DIFFUSE),
		"sun diffuse (§5.2)")
	expect_true(_arrays_approx(sun.get("terrain", {}).get("to_sun", []), SUN_TO_WORLD),
		"sun to_sun (§5.2)")
	expect_eq(sun.get("terrain", {}).get("provenance", ""), "decoded", "sun provenance")
	expect_eq(sun.get("sky", {}).get("provenance", ""), "native", "sky provenance (§5.10)")
	expect_eq(report.get("detail_overlay", {}).get("policy", ""), "opt_in",
		"overlay policy opt-in (§5.6)")


func test_terrain_ps11_material_builds() -> void:
	begin_test("test_terrain_ps11_material_builds")
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return
	var texture := _synthetic_texture()
	var builder = _builder_or_skip()
	if builder == null:
		return
	var built: Dictionary = builder.build_terrain_ps11_material(
			texture, texture, texture, false, false, false)
	expect_true(bool(built.get("built", false)), "ps11 built: %s" % [built.get("reason", "")])
	expect_eq(built.get("kind", ""), "shader", "ps11 kind")
	expect_eq(built.get("family", ""), "Terrain", "ps11 family")
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "ps11 material type")
	if not (material is ShaderMaterial):
		return
	var shader: Shader = (material as ShaderMaterial).get_shader()
	expect_eq(shader.resource_path, TERRAIN_PS11_PATH, "ps11 shader path")
	expect_eq((material as ShaderMaterial).get_meta("material_provenance"), "decoded",
		"ps11 provenance meta")
	# The decoded uniforms land with the plan's values (§5.2).
	expect_true(is_equal_approx(float((material as ShaderMaterial)
			.get_shader_parameter("detail_uv_scale")), 8.0), "detail_uv_scale 8")
	var sun_ambient: Vector3 = ((material as ShaderMaterial)
			.get_shader_parameter("sun_ambient"))
	expect_true(is_equal_approx(sun_ambient.x, SUN_AMBIENT[0])
			and is_equal_approx(sun_ambient.y, SUN_AMBIENT[1])
			and is_equal_approx(sun_ambient.z, SUN_AMBIENT[2]), "sun_ambient (§5.2)")
	var sun_to_world: Vector3 = ((material as ShaderMaterial)
			.get_shader_parameter("sun_to_world"))
	expect_true(is_equal_approx(sun_to_world.x, SUN_TO_WORLD[0])
			and is_equal_approx(sun_to_world.y, SUN_TO_WORLD[1])
			and is_equal_approx(sun_to_world.z, SUN_TO_WORLD[2]), "sun_to_world (§5.2)")
	# No invented uniforms: the ps_1.1 material sets only its own declared
	# uniforms; the overlay family's uniforms stay unset (the builder sets
	# only what the shader declares — shader_has_uniform).
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_overlay") == null,
		"ps11 sets no overlay sampler")
	expect_true((material as ShaderMaterial).get_shader_parameter("color4_x") == null,
		"ps11 sets no COLOR4 uniform")
	# The samplers are bound.
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_base") is Texture2D,
		"texture_base bound")
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_weight") is Texture2D,
		"texture_weight bound")
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_detail") is Texture2D,
		"texture_detail bound")


func test_terrain_overlay_material_builds() -> void:
	begin_test("test_terrain_overlay_material_builds")
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return
	var texture := _synthetic_texture()
	var builder = _builder_or_skip()
	if builder == null:
		return
	var built: Dictionary = builder.build_terrain_overlay_material(
			texture, texture, false, 1.0)
	expect_true(bool(built.get("built", false)), "overlay built: %s" % [built.get("reason", "")])
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "overlay material type")
	if not (material is ShaderMaterial):
		return
	var shader: Shader = (material as ShaderMaterial).get_shader()
	expect_eq(shader.resource_path, TERRAIN_OVERLAY_PATH, "overlay shader path")
	expect_eq((material as ShaderMaterial).get_meta("detail_overlay_policy"), "opt_in",
		"overlay policy meta (§5.6)")
	# COLOR4.x uniform fallback + the decoded §5.6 constants.
	expect_true(is_equal_approx(float((material as ShaderMaterial)
			.get_shader_parameter("color4_x")), 1.0), "color4_x default")
	expect_true(is_equal_approx(float((material as ShaderMaterial)
			.get_shader_parameter("detail_uv_scale")), 4.0), "overlay detail_uv_scale 4")
	expect_true(is_equal_approx(float((material as ShaderMaterial)
			.get_shader_parameter("fade_start_m")), 32.0), "fade_start_m 32")
	expect_true((material as ShaderMaterial).get_shader_parameter("shadow_mask") is Texture2D,
		"shadow_mask bound")
	# No invented uniforms: the overlay material sets only its own declared
	# uniforms; the ps_1.1 family's uniforms stay unset.
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_base") == null,
		"overlay sets no ps_1.1 sampler")
	expect_true((material as ShaderMaterial).get_shader_parameter("sun_ambient") == null,
		"overlay sets no sun uniform")
	# The white 1x1 mask fallback binds when no mask is supplied (documented).
	var fallback: Dictionary = builder.build_terrain_overlay_material(
			texture, null, false, 1.0)
	expect_true(bool(fallback.get("built", false)), "overlay white-mask built")
	var fallback_material: Variant = fallback.get("material")
	if fallback_material is ShaderMaterial:
		var mask: Variant = ((fallback_material as ShaderMaterial)
				.get_shader_parameter("shadow_mask"))
		expect_true(mask is Texture2D, "white mask bound")
		if mask is Texture2D:
			expect_eq((mask as Texture2D).get_width(), 1, "white mask width")
			expect_eq((mask as Texture2D).get_height(), 1, "white mask height")


func test_terrain_missing_textures_stand_in_checker() -> void:
	begin_test("test_terrain_missing_textures_stand_in_checker")
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return
	# Missing bytes stand the diagnostic 8x8 checker in (fallback, §4.3) —
	# documented, never a crash, never fabricated content.
	var builder = _builder_or_skip()
	if builder == null:
		return
	var built: Dictionary = builder.build_terrain_ps11_material(
			null, null, null, true, true, true)
	expect_true(bool(built.get("built", false)), "missing-texture built")
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "missing-texture material type")
	if material is ShaderMaterial:
		var sampler: Variant = (material as ShaderMaterial).get_shader_parameter("texture_base")
		expect_true(sampler is Texture2D, "checker assigned")
		if sampler is Texture2D:
			expect_eq((sampler as Texture2D).get_width(), 8, "checker width")
			expect_eq((sampler as Texture2D).get_height(), 8, "checker height")
		var notes: Array = built.get("notes", [])
		expect_false(notes.is_empty(), "missing-texture notes")
	# An unmapped family never crashes: the builder reports, the caller keeps
	# its StandardMaterial3D (the W2.1 contract).
	var overlay: Dictionary = builder.build_terrain_overlay_material(
			null, null, true, 0.5)
	expect_true(bool(overlay.get("built", false)), "overlay missing-texture built")


func test_terrain_sun_setup_deterministic() -> void:
	begin_test("test_terrain_sun_setup_deterministic")
	var report: Dictionary = _report_or_skip()
	if report.is_empty():
		return
	var sun: Dictionary = report.get("sun", {})
	var light: Dictionary = sun.get("directional_light", {})
	expect_eq(light.get("provenance", ""), "native", "directional light provenance (§5.10)")
	expect_true(is_equal_approx(float(light.get("energy", 0.0)), 0.85),
		"directional light energy 0.85 (§5.10)")
	var color: Array = light.get("color", [])
	expect_true(_arrays_approx(color, [1.0, 0.96, 0.88]), "mesh sun colour (§5.10)")
	var direction: Array = light.get("direction", [])
	expect_eq(direction.size(), 3, "direction size")
	# The unit direction of the §5.10 raw vector (-0.45, 0.85, 0.55).
	var length: float = sqrt(float(direction[0]) * float(direction[0])
			+ float(direction[1]) * float(direction[1])
			+ float(direction[2]) * float(direction[2]))
	expect_true(absf(length - 1.0) < 0.00001, "direction is unit length")
	# Determinism: two reports carry the identical setup.
	var again: Dictionary = _report_or_skip()
	expect_eq(again.get("sun", {}).get("directional_light", {}), light,
		"directional light determinism")
