extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W2.3 sky/atmosphere + W2.4 water surface
## (docs/playability-plan.md W2.3/W2.4; docs/decoding-reference.md sections
## 5.10/5.5): the sky setup report shape + pins (native §5.10 constants, the
## fog law landing on FOG_MODE_DEPTH, the ProceduralSkyMaterial mapping, the
## DirectionalLight3D -Z emission basis), the water render report shape +
## pins (§5.5 geometry/texture/coverage, the declared-only uniform scan),
## the jc_water ShaderMaterial build (synthetic textures only) and the scene
## nodes (sky environment + light, water surface at level 70). The shader
## library count stays 17 (no new .gdshader files).
##
## The suite needs the native extension (ClassDB classes JCGameBridge /
## JCMaterialBuilder). When it is not loaded (a bare CI checkout), every
## test returns early: the pure-GDScript skeleton stays testable without the
## binary (run_tests.gd contract). The corpus census (water texture record
## 2815089603) lives in tests/cpp/test_water_render_plan.cpp.

const WATER_SHADER_PATH := "res://shaders/jc_water.gdshader"

## The §5.10 native sky constants (exact; docs/decoding-reference.md §5.10).
const SKY_ZENITH := [0.16, 0.34, 0.64]
const SKY_HORIZON := [0.64, 0.71, 0.77]
const SKY_GROUND := [0.20, 0.19, 0.17]
const SKY_AMBIENT := [0.38, 0.44, 0.52]
const SKY_MESH_SUN := [1.0, 0.96, 0.88]

## The §5.5 decoded water constants (exact).
const WATER_C8 := [0.293598, 0.814033, 0.501149]
const WATER_C9 := [0.154765, 0.144245, 0.140208]

## The §5.10 fog law at the pinned native inputs (far 4000, radius 16384):
## fog_end = min(0.9*4000, 1.25*16384) = 3600; fog_start = 0.45*3600 = 1620.
const FOG_START_M := 1620.0
const FOG_END_M := 3600.0


func _bridge_or_skip():
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge")


func _builder_or_skip():
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return null
	return ClassDB.instantiate("JCMaterialBuilder")


func _sky_report_or_skip() -> Dictionary:
	var bridge = _bridge_or_skip()
	if bridge == null:
		return {}
	return bridge.sky_setup_report()


func _water_report_or_skip() -> Dictionary:
	var bridge = _bridge_or_skip()
	if bridge == null:
		return {}
	return bridge.water_render_report()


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


func _unit_sun_direction() -> Vector3:
	# The unit vector of the §5.10 raw sun (-0.45, 0.85, 0.55).
	var raw := Vector3(-0.45, 0.85, 0.55)
	return raw.normalized()


func test_sky_setup_report_shape_and_pins() -> void:
	begin_test("test_sky_setup_report_shape_and_pins")
	var report: Dictionary = _sky_report_or_skip()
	if report.is_empty():
		return
	for key: String in ["provenance", "evidence", "constants", "fog", "sky_material",
			"ambient", "directional_light", "gaps"]:
		expect_true(report.has(key), "report key missing: %s" % key)
	expect_eq(report.get("provenance", ""), "native", "sky report provenance (§5.10)")
	# The native constants (§5.10).
	var constants: Dictionary = report.get("constants", {})
	expect_eq(constants.get("provenance", ""), "native", "constants provenance")
	expect_true(_arrays_approx(constants.get("zenith", []), SKY_ZENITH), "zenith (§5.10)")
	expect_true(_arrays_approx(constants.get("horizon_fog", []), SKY_HORIZON),
		"horizon/fog (§5.10)")
	expect_true(_arrays_approx(constants.get("ground_ambient", []), SKY_GROUND),
		"ground ambient (§5.10)")
	expect_true(_arrays_approx(constants.get("sky_ambient", []), SKY_AMBIENT),
		"sky ambient (§5.10)")
	expect_true(_arrays_approx(constants.get("mesh_sun_color", []), SKY_MESH_SUN),
		"mesh sun colour (§5.10)")
	expect_true(is_equal_approx(float(constants.get("sun_intensity", 0.0)), 0.85),
		"sun intensity 0.85 (§5.10)")
	# The fog: the §5.10 law lands on FOG_MODE_DEPTH begin/end.
	var fog: Dictionary = report.get("fog", {})
	expect_eq(fog.get("godot_mode", ""), "FOG_MODE_DEPTH", "fog mode")
	expect_eq(fog.get("provenance", ""), "native", "fog provenance")
	expect_true(is_equal_approx(float(fog.get("fog_start_m", 0.0)), FOG_START_M),
		"fog_start 1620 (§5.10 law at far 4000)")
	expect_true(is_equal_approx(float(fog.get("fog_end_m", 0.0)), FOG_END_M),
		"fog_end 3600 (§5.10 law at far 4000)")
	expect_true(is_equal_approx(float(fog.get("godot_depth_begin", -1.0)), FOG_START_M),
		"fog_depth_begin = fog_start")
	expect_true(is_equal_approx(float(fog.get("godot_depth_end", -1.0)), FOG_END_M),
		"fog_depth_end = fog_end")
	expect_true(_arrays_approx(fog.get("fog_light_color", []), SKY_HORIZON),
		"fog tint = horizon/fog colour")
	# The ProceduralSkyMaterial mapping (native).
	var sky_material: Dictionary = report.get("sky_material", {})
	expect_eq(sky_material.get("provenance", ""), "native", "sky material provenance")
	expect_true(_arrays_approx(sky_material.get("sky_top_color", []), SKY_ZENITH),
		"sky_top = zenith")
	expect_true(_arrays_approx(sky_material.get("sky_horizon_color", []), SKY_HORIZON),
		"sky_horizon = horizon/fog")
	expect_true(_arrays_approx(sky_material.get("ground_bottom_color", []), SKY_GROUND),
		"ground_bottom = ground ambient")
	# ground_horizon = fog*0.72 (§5.10 below-horizon rule).
	var ground_horizon: Array = sky_material.get("ground_horizon_color", [])
	var expected_horizon: Array = []
	for value: float in SKY_HORIZON:
		expected_horizon.append(value * 0.72)
	expect_true(_arrays_approx(ground_horizon, expected_horizon),
		"ground_horizon = fog*0.72 (§5.10)")
	# The ambient (native mapping: the sky term).
	var ambient: Dictionary = report.get("ambient", {})
	expect_eq(ambient.get("source", ""), "color", "ambient source")
	expect_true(_arrays_approx(ambient.get("color", []), SKY_AMBIENT), "ambient colour")
	# The gaps are documented (sun disc/glow, the per-normal mix, the curve).
	var gaps: Array = report.get("gaps", [])
	expect_false(gaps.is_empty(), "sky gaps documented")
	# Determinism: two reports are identical.
	var again: Dictionary = _sky_report_or_skip()
	expect_eq(again.get("fog", {}), fog, "fog determinism")
	expect_eq(again.get("directional_light", {}), report.get("directional_light", {}),
		"light determinism")


func test_sky_setup_light_basis_deterministic() -> void:
	begin_test("test_sky_setup_light_basis_deterministic")
	var report: Dictionary = _sky_report_or_skip()
	if report.is_empty():
		return
	var light: Dictionary = report.get("directional_light", {})
	expect_eq(light.get("provenance", ""), "native", "light provenance (§5.10)")
	expect_true(is_equal_approx(float(light.get("energy", 0.0)), 0.85),
		"light energy 0.85 (§5.10)")
	expect_true(_arrays_approx(light.get("color", []), SKY_MESH_SUN),
		"light colour = mesh sun (§5.10)")
	var direction: Array = light.get("direction", [])
	expect_eq(direction.size(), 3, "direction size")
	# The direction is the unit vector of the §5.10 raw sun.
	var unit: Vector3 = _unit_sun_direction()
	expect_true(is_equal_approx(float(direction[0]), unit.x)
			and is_equal_approx(float(direction[1]), unit.y)
			and is_equal_approx(float(direction[2]), unit.z),
		"direction = unit(§5.10 raw sun)")
	# The basis: +Z along the to-sun direction (Godot's DirectionalLight3D
	# emits along -Z, so the emission is -to_sun: sun -> scene).
	var basis: Dictionary = light.get("basis", {})
	var z_axis := Vector3(
		float((basis.get("z", []) as Array)[0]),
		float((basis.get("z", []) as Array)[1]),
		float((basis.get("z", []) as Array)[2]))
	expect_true((z_axis - unit).length() < 0.00001, "basis +Z = to-sun direction")
	var x_axis := Vector3(
		float((basis.get("x", []) as Array)[0]),
		float((basis.get("x", []) as Array)[1]),
		float((basis.get("x", []) as Array)[2]))
	var y_axis := Vector3(
		float((basis.get("y", []) as Array)[0]),
		float((basis.get("y", []) as Array)[1]),
		float((basis.get("y", []) as Array)[2]))
	expect_true(absf(x_axis.dot(y_axis)) < 0.00001, "basis x ⊥ y")
	expect_true(absf(x_axis.dot(z_axis)) < 0.00001, "basis x ⊥ z")
	expect_true(absf(y_axis.dot(z_axis)) < 0.00001, "basis y ⊥ z")
	expect_true(x_axis.cross(y_axis).distance_to(z_axis) < 0.00001, "basis right-handed")
	# The emission (-Z) is -to_sun.
	var emission: Vector3 = -z_axis
	expect_true((emission + unit).length() < 0.00001, "emission = -to_sun (sun -> scene)")


func test_sky_nodes_built() -> void:
	begin_test("test_sky_nodes_built")
	if not ClassDB.class_exists("JCGameBridge"):
		return
	# The scene instance (main.tscn has World3D); initialize() is manual (the
	# instance is not in the tree, so _ready never fires).
	var previous: String = set_game_root("")
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		set_game_root(previous)
		return
	var root: Node = packed.instantiate()
	if root == null:
		fail("main scene instantiates")
		set_game_root(previous)
		return
	root.initialize()
	# The sky environment: procedural sky + depth fog at the §5.10 values.
	var environment: WorldEnvironment = root.sky_environment
	expect_true(environment != null, "sky environment built")
	if environment != null:
		expect_eq(environment.name, JCGameRoot.SKY_ENVIRONMENT_NODE_NAME, "sky node name")
		var env: Environment = environment.environment
		expect_true(env != null, "environment assigned")
		if env != null:
			expect_eq(int(env.background_mode), int(Environment.BG_SKY), "background sky")
			# Godot 4.4 shape: Environment.sky is a Sky holding a sky material.
			expect_true(env.sky != null, "sky assigned")
			expect_true(env.sky != null and env.sky.sky_material is ProceduralSkyMaterial,
				"procedural sky material")
			if env.sky != null and env.sky.sky_material is ProceduralSkyMaterial:
				var sky := env.sky.sky_material as ProceduralSkyMaterial
				expect_true(sky.sky_top_color.is_equal_approx(Color(
					SKY_ZENITH[0], SKY_ZENITH[1], SKY_ZENITH[2], 1.0)),
					"sky_top = zenith (§5.10)")
				expect_true(sky.sky_horizon_color.is_equal_approx(Color(
					SKY_HORIZON[0], SKY_HORIZON[1], SKY_HORIZON[2], 1.0)),
					"sky_horizon = horizon/fog (§5.10)")
			expect_eq(int(env.fog_mode), int(Environment.FOG_MODE_DEPTH), "fog mode depth")
			expect_true(bool(env.fog_enabled), "fog enabled")
			expect_true(is_equal_approx(float(env.fog_depth_begin), FOG_START_M),
				"fog_depth_begin = fog_start")
			expect_true(is_equal_approx(float(env.fog_depth_end), FOG_END_M),
				"fog_depth_end = fog_end")
	# The light: the basis emits along -Z = -to_sun (deterministic). The
	# local basis is asserted (the scene chain is identity, so local ==
	# global on the frontend; Godot 4.4's global_basis getter reads identity
	# for nodes outside the tree — the test instance is not in the tree).
	var light: DirectionalLight3D = root.sky_light
	expect_true(light != null, "sky light built")
	if light != null:
		expect_eq(light.name, JCGameRoot.SKY_LIGHT_NODE_NAME, "light node name")
		expect_true(is_equal_approx(float(light.light_energy), 0.85), "light energy 0.85")
		var emission: Vector3 = light.basis * Vector3(0.0, 0.0, -1.0)
		var unit: Vector3 = _unit_sun_direction()
		expect_true((emission + unit).length() < 0.00001,
			"light emits -to_sun (§5.10 basis)")
	root.free()
	set_game_root(previous)


func test_water_render_report_shape_and_pins() -> void:
	begin_test("test_water_render_report_shape_and_pins")
	var report: Dictionary = _water_report_or_skip()
	if report.is_empty():
		return
	for key: String in ["geometry", "scene_coverage", "texture", "uniforms",
			"reflection_default", "hash"]:
		expect_true(report.has(key), "report key missing: %s" % key)
	# The geometry plan (§5.5 capture + clipmap).
	var geometry: Dictionary = report.get("geometry", {})
	expect_eq(int(geometry.get("strip_count", -1)), 28, "28 strips (§5.5)")
	expect_eq(int(geometry.get("high_strip_count", -1)), 13, "13 high strips")
	expect_eq(int(geometry.get("low_strip_count", -1)), 15, "15 low strips")
	expect_eq(int(geometry.get("high_grid_n", -1)), 17, "N=17 within 112 m")
	expect_eq(int(geometry.get("low_grid_n", -1)), 5, "N=5 beyond 112 m")
	expect_eq(int(geometry.get("high_primitives", -1)), 572, "572 = 2*17^2-6")
	expect_eq(int(geometry.get("low_primitives", -1)), 44, "44 = 2*5^2-6")
	expect_true(is_equal_approx(float(geometry.get("water_level_m", 0.0)), 70.0),
		"water level 70 (§5.5 sea c6.y)")
	expect_true(is_equal_approx(float(geometry.get("tile_size_m", 0.0)), 32.0),
		"tile size 32 (§5.5 c6)")
	expect_eq(int(geometry.get("clipmap_level_min", -1)), 5, "clipmap level 5")
	expect_eq(int(geometry.get("clipmap_level_max", -1)), 12, "clipmap level 12")
	expect_eq(str(geometry.get("capture_provenance", "")), "decoded",
		"capture provenance decoded")
	# The native scene coverage (one fixed plane over the island + margin).
	var coverage: Dictionary = report.get("scene_coverage", {})
	expect_eq(str(coverage.get("provenance", "")), "native", "coverage provenance native")
	expect_true(is_equal_approx(float(coverage.get("level_m", 0.0)), 70.0),
		"coverage level 70")
	expect_true(is_equal_approx(float(coverage.get("extent_m", 0.0)), 40960.0),
		"coverage extent 40960 (island + 2 x 4096 margin)")
	# W14.12 (C1): the decoded clipmap rule entry (the live per-camera counts
	# come from JCGameBridge.water_clipmap_plan).
	var clipmap: Dictionary = report.get("clipmap", {})
	expect_eq(clipmap.get("levels", []), [5, 12], "clipmap levels 5..12")
	expect_eq(int(clipmap.get("cells_per_axis", -1)), 8, "clipmap 8x8 cells")
	expect_eq(clipmap.get("window", []), [-4, 3], "clipmap window -4..+3")
	expect_eq(int(clipmap.get("high_proximity_m", -1)), 112, "clipmap 112 m split")
	expect_eq(int(clipmap.get("accept_frame4230_tiles", -1)), 406, "frame4230 tiles pin")
	expect_eq(int(clipmap.get("accept_frame4230_triangles", -1)), 26432,
		"frame4230 triangles pin")
	expect_eq(int(clipmap.get("accept_default_start_tiles", -1)), 375, "default tiles pin")
	expect_eq(int(clipmap.get("accept_default_start_triangles", -1)), 31200,
		"default triangles pin")
	expect_eq(str(clipmap.get("provenance", "")), "decoded", "clipmap provenance decoded")
	# The texture plan (record 2815089603).
	var texture: Dictionary = report.get("texture", {})
	expect_eq(int(texture.get("record_id", -1)), 2815089603, "t3 record 2815089603 (§5.5)")
	expect_eq(int(texture.get("width", -1)), 128, "t3 width 128")
	expect_eq(int(texture.get("height", -1)), 128, "t3 height 128")
	expect_eq(int(texture.get("mip_count", -1)), 1, "t3 one mip")
	expect_eq(str(texture.get("format", "")), "A8R8G8B8", "t3 format")
	expect_eq(str(texture.get("provenance", "")), "decoded", "texture provenance decoded")
	# The uniform scan: declared-only, never invented.
	var uniforms: Dictionary = report.get("uniforms", {})
	var declared: Array = uniforms.get("declared", [])
	for name: String in ["texture_detail", "texture_reflection", "water_c8", "water_c9",
			"reflection_enabled"]:
		expect_true(declared.has(name), "jc_water declares %s" % name)
	var set_list: Array = uniforms.get("set", [])
	expect_true(set_list.has("texture_detail"), "texture_detail set")
	expect_false(set_list.has("texture_reflection"),
		"texture_reflection NOT set (reflection default off)")
	var gaps: Array = uniforms.get("gaps", [])
	expect_true(gaps.is_empty(), "jc_water uniform gaps: %s" % [gaps])
	# Reflection default off (§5.5 verdict).
	expect_eq(report.get("reflection_default", ""), "off", "reflection default off")
	# Determinism: the same report hashes the same twice.
	var again: Dictionary = _water_report_or_skip()
	expect_eq(again.get("hash", -1), report.get("hash", -2), "water report hash determinism")


func test_water_material_builds() -> void:
	begin_test("test_water_material_builds")
	if not ClassDB.class_exists("JCMaterialBuilder"):
		return
	var builder = _builder_or_skip()
	if builder == null:
		return
	var texture := _synthetic_texture()
	var built: Dictionary = builder.build_water_material(texture, false)
	expect_true(bool(built.get("built", false)), "water built: %s" % [built.get("reason", "")])
	expect_eq(built.get("kind", ""), "shader", "water kind")
	expect_eq(built.get("family", ""), "WaterSurface", "water family")
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "water material type")
	if not (material is ShaderMaterial):
		return
	var shader: Shader = (material as ShaderMaterial).get_shader()
	expect_eq(shader.resource_path, WATER_SHADER_PATH, "water shader path")
	expect_eq((material as ShaderMaterial).get_meta("material_provenance"), "decoded",
		"water provenance meta")
	expect_eq((material as ShaderMaterial).get_meta("reflection_default"), "off",
		"water reflection meta (§5.5)")
	# The decoded constants land (§5.5 c8/c9); reflection stays off.
	var c8: Vector3 = (material as ShaderMaterial).get_shader_parameter("water_c8")
	expect_true(is_equal_approx(c8.x, WATER_C8[0]) and is_equal_approx(c8.y, WATER_C8[1])
			and is_equal_approx(c8.z, WATER_C8[2]), "water_c8 (§5.5)")
	var c9: Vector3 = (material as ShaderMaterial).get_shader_parameter("water_c9")
	expect_true(is_equal_approx(c9.x, WATER_C9[0]) and is_equal_approx(c9.y, WATER_C9[1])
			and is_equal_approx(c9.z, WATER_C9[2]), "water_c9 (§5.5)")
	expect_true(is_equal_approx(float((material as ShaderMaterial)
			.get_shader_parameter("reflection_enabled")), 0.0),
		"reflection_enabled 0 (§5.5 verdict)")
	# The t3 sampler is bound; the reflection sampler is NOT (default off).
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_detail") is Texture2D,
		"texture_detail bound")
	expect_true((material as ShaderMaterial).get_shader_parameter("texture_reflection") == null,
		"texture_reflection unbound")
	# Missing bytes stand the diagnostic checker in (fallback, §4.3).
	var missing: Dictionary = builder.build_water_material(null, true)
	expect_true(bool(missing.get("built", false)), "missing-texture built")
	var missing_material: Variant = missing.get("material")
	if missing_material is ShaderMaterial:
		var sampler: Variant = (missing_material as ShaderMaterial) \
				.get_shader_parameter("texture_detail")
		expect_true(sampler is Texture2D, "checker assigned")
		if sampler is Texture2D:
			expect_eq((sampler as Texture2D).get_width(), 8, "checker width")
			expect_eq((sampler as Texture2D).get_height(), 8, "checker height")


func test_water_surface_node() -> void:
	begin_test("test_water_surface_node")
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCMaterialBuilder"):
		return
	# The scene instance (main.tscn has World3D); without an installation the
	# t3 texture is a labelled skip (the checker stands in) — the node still
	# builds (the geometry/level are decoded, the coverage rule native).
	var previous: String = set_game_root("")
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		set_game_root(previous)
		return
	var root: Node = packed.instantiate()
	if root == null:
		fail("main scene instantiates")
		set_game_root(previous)
		return
	root.initialize()
	var surface: MeshInstance3D = root.water_mesh_instance
	expect_true(surface != null, "water surface built")
	if surface != null:
		expect_eq(surface.name, JCGameRoot.WATER_SURFACE_NODE_NAME, "water node name")
		# The surface sits at the decoded water level (70).
		expect_true(is_equal_approx(float(surface.position.y), 70.0),
			"water surface at y=70 (§5.5)")
		# No terrain attached in this test: the single plane is the LABELLED
		# native fallback (the decoded clipmap needs the heightfield).
		expect_eq(str(surface.get_meta("water_geometry", "")), "single_plane_fallback",
			"no terrain -> labelled single-plane fallback")
		expect_eq(root.water_geometry, "single_plane_fallback", "water geometry label")
		expect_true(surface.mesh is PlaneMesh, "water mesh is a plane fallback")
		if surface.mesh is PlaneMesh:
			expect_true(is_equal_approx(float((surface.mesh as PlaneMesh).size.x), 40960.0),
				"plane extent 40960 (native coverage rule)")
		# The jc_water ShaderMaterial.
		expect_true(surface.material_override is ShaderMaterial, "water material override")
		if surface.material_override is ShaderMaterial:
			expect_eq((surface.material_override as ShaderMaterial).get_shader().resource_path,
				WATER_SHADER_PATH, "water shader path")
		# The report is attached for diagnostics.
		expect_false(root.water_report.is_empty(), "water report attached")
		expect_eq(int((root.water_report.get("texture", {}) as Dictionary)
				.get("record_id", -1)), 2815089603, "water report record")
	root.free()
	set_game_root(previous)


func test_shader_library_count_stays_17() -> void:
	begin_test("test_shader_library_count_stays_17")
	# W2.3/W2.4 land on Godot built-ins (ProceduralSkyMaterial / PlaneMesh /
	# jc_water.gdshader): no new .gdshader files. The library stays 17.
	var dir := DirAccess.open("res://shaders")
	expect_true(dir != null, "shaders directory opens")
	if dir == null:
		return
	var count: int = 0
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		if not dir.current_is_dir() and name.ends_with(".gdshader"):
			count += 1
		name = dir.get_next()
	dir.list_dir_end()
	expect_eq(count, 17, "shader library stays 17 (no new .gdshader files)")
