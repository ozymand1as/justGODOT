extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W2.5 projected shadow mask (docs/playability-plan.md W2.5;
## docs/decoding-reference.md section 5.6): the shadow report shape + pins
## (1024^2 X8R8G8B8 white clear, exact receiver rows, light basis, caster
## census, 64 m follow rule, declared-only overlay uniforms), the
## jc_shadow_mask coverage material (black caster / white writer), the scene
## nodes (SubViewport + orthographic light camera + caster override material
## + HUD multiply overlay), the A/B toggle, the camera-follow update and
## headless safety. Synthetic only - no install root, no corpus, no wall
## clock. The corpus has no shadow-mask record: the captured target is a
## runtime render target, not an archive record.
##
## The suite needs the native extension (ClassDB classes JCGameBridge /
## JCMaterialBuilder). When it is not loaded (a bare CI checkout), every test
## returns early: the pure-GDScript skeleton stays testable without the
## binary (run_tests.gd contract).

const SHADOW_SHADER_PATH := "res://shaders/jc_shadow_mask.gdshader"

## §5.6 captured constants (exact).
const CAPTURED_EYE := Vector3(14803.628, 123.680, -13790.794)
const CAPTURED_CENTRE := Vector3(14729.7539, 66.9762, -13768.7523)
const TO_SUN := Vector3(0.293697, 0.813998, 0.501149)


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
	return bridge.shadow_render_report()


func _vec3(values: Array) -> Vector3:
	if values.size() != 3:
		return Vector3.ZERO
	return Vector3(float(values[0]), float(values[1]), float(values[2]))


## Approximate element-wise array comparison (the report carries C++ floats;
## exact equality would fail on the float -> double conversion).
func _arrays_approx(a: Array, b: Array) -> bool:
	if a.size() != b.size():
		return false
	for i: int in range(a.size()):
		if not is_equal_approx(float(a[i]), float(b[i])):
			return false
	return true


## The main scene in the test tree (the scene owns World3D/HudLayer).
func _main_scene_in_tree():
	var packed := load("res://scenes/main.tscn") as PackedScene
	if packed == null:
		fail("main scene missing")
		return null
	var instance := packed.instantiate() as JCGameRoot
	if instance == null:
		fail("main scene root is not JCGameRoot")
		return null
	scene_tree.root.add_child(instance)
	return instance


func test_shadow_report_shape_and_pins() -> void:
	begin_test("test_shadow_report_shape_and_pins")
	var report: Dictionary = _report_or_skip()
	if report.is_empty():
		return
	for key: String in ["provenance", "evidence", "target", "receiver", "light",
			"projection", "casters", "follow", "overlay", "hash"]:
		expect_true(report.has(key), "report key missing: %s" % key)
	# The captured target (§5.6): 1024^2 X8R8G8B8, white clear, black coverage.
	var target: Dictionary = report.get("target", {})
	expect_eq(int(target.get("width", 0)), 1024, "mask width 1024 (§5.6)")
	expect_eq(int(target.get("height", 0)), 1024, "mask height 1024 (§5.6)")
	expect_eq(str(target.get("format", "")), "X8R8G8B8", "mask format X8R8G8B8 (§5.6)")
	expect_eq(str(target.get("provenance", "")), "decoded", "target provenance")
	expect_true(_arrays_approx(target.get("clear_color", []), [1.0, 1.0, 1.0, 1.0]),
		"white clear (§5.6)")
	expect_true(_arrays_approx(target.get("coverage_color", []), [0.0, 0.0, 0.0]),
		"black coverage (§5.6)")
	expect_true(_arrays_approx(target.get("coverage_color_white", []), [1.0, 1.0, 1.0]),
		"white writers (§5.6)")
	expect_true(is_equal_approx(float(target.get("captured_white_fraction", 0.0)), 0.9957),
		"captured 99.57% white (§5.6)")
	expect_eq(int(target.get("captured_black_pixels", 0)), 1312,
		"captured 1,312 black pixels (§5.6)")
	# The exact receiver rows (§5.6): u row pinned, half extents, depth.
	var receiver: Dictionary = report.get("receiver", {})
	var rows: Array = receiver.get("rows", [])
	expect_eq(rows.size(), 3, "receiver rows")
	expect_true(_arrays_approx(rows[0], [0.00361076, 0.0, -0.00211607, -81.819]),
		"u row (§5.6)")
	expect_true(_arrays_approx(rows[1], [0.00148176, -0.00189144, 0.0025284, 13.6147]),
		"v row (§5.6)")
	expect_true(_arrays_approx(rows[2], [-0.000693778, -0.002126, -0.00118383, -5.28847]),
		"depth row (§5.6)")
	expect_true(_arrays_approx(receiver.get("half_extents_m", []), [119.48848, 143.34969]),
		"half extents (§5.6)")
	expect_true(is_equal_approx(float(receiver.get("depth_span_m", 0.0)), 395.26481),
		"depth 395.26481 (§5.6)")
	expect_true(is_equal_approx(float(receiver.get("depth_axis_offset_deg", 0.0)), 2.67),
		"depth axis 2.67 deg off c13 (§5.6)")
	# The light: decoded c13 + a native orthonormal basis.
	var light: Dictionary = report.get("light", {})
	expect_eq(str(light.get("direction_provenance", "")), "decoded",
		"light direction provenance (§5.6)")
	expect_true(_arrays_approx(light.get("to_sun", []), [TO_SUN.x, TO_SUN.y, TO_SUN.z]),
		"c13 to-sun (§5.6)")
	var basis: Dictionary = light.get("basis", {})
	var x := _vec3(basis.get("x", []))
	var y := _vec3(basis.get("y", []))
	var z := _vec3(basis.get("z", []))
	expect_true(absf(x.length() - 1.0) < 0.00001, "basis x unit")
	expect_true(absf(y.length() - 1.0) < 0.00001, "basis y unit")
	expect_true(absf(z.length() - 1.0) < 0.00001, "basis z unit")
	expect_true((z - TO_SUN.normalized()).length() < 0.00001, "basis +Z = to-sun")
	expect_true(absf(x.dot(y)) < 0.00001, "basis x perp y")
	expect_true(absf(x.dot(z)) < 0.00001, "basis x perp z")
	expect_true(absf(y.dot(z)) < 0.00001, "basis y perp z")
	expect_true(x.cross(y).distance_to(z) < 0.00001, "basis right-handed")
	expect_eq(str(basis.get("provenance", "")), "native", "basis construction native")
	# The projection mapping (decoded extents, native engine mapping).
	var projection: Dictionary = report.get("projection", {})
	expect_true(is_equal_approx(float(projection.get("ortho_size_m", 0.0)),
		2.0 * 143.34969), "ortho size = 2*half_height")
	expect_true(is_equal_approx(float(projection.get("eye_distance_m", 0.0)),
		395.26481 * 0.5), "eye distance = depth/2")
	expect_eq(str(projection.get("extent_provenance", "")), "decoded",
		"projection extents decoded")
	expect_eq(str(projection.get("mapping_provenance", "")), "native",
		"projection engine mapping native")
	# Casters: the census (111) + the decoded kinds + the native policy.
	var casters: Dictionary = report.get("casters", {})
	var writers: Dictionary = casters.get("captured_writers", {})
	expect_eq(int(writers.get("black_point_instanced", 0)), 41, "41 black writers")
	expect_eq(int(writers.get("white_point_instanced", 0)), 41, "41 white writers")
	expect_eq(int(writers.get("skinned_player", 0)), 23, "23 skinned player")
	expect_eq(int(writers.get("vegetation", 0)), 6, "6 vegetation")
	expect_eq(int(writers.get("total", 0)), 111, "111 writers total (§5.6)")
	expect_eq((casters.get("kinds", []) as Array).size(), 5, "5 decoded caster kinds")
	expect_false(bool(casters.get("receiver_depth_compare", true)),
		"no receiver depth compare (§5.6)")
	expect_true(bool(casters.get("native_depth_compare_regression", false)),
		"native compare is a measured regression")
	# Follow rule: 64 m cells from the captured eye.
	var follow: Dictionary = report.get("follow", {})
	expect_true(is_equal_approx(float(follow.get("cell_size_m", 0.0)), 64.0),
		"follow cell 64 m (§5.6)")
	expect_true(_arrays_approx(follow.get("captured_eye", []),
		[CAPTURED_EYE.x, CAPTURED_EYE.y, CAPTURED_EYE.z]), "captured eye")
	expect_true(_arrays_approx(follow.get("captured_centre", []),
		[CAPTURED_CENTRE.x, CAPTURED_CENTRE.y, CAPTURED_CENTRE.z]), "captured centre")
	# Overlay: declared-only uniform scan (coverage_color is the only one).
	var overlay: Dictionary = report.get("overlay", {})
	expect_eq(overlay.get("shader", ""), SHADOW_SHADER_PATH, "shadow shader path")
	expect_eq(overlay.get("declared", []), ["coverage_color"], "declared uniforms")
	expect_eq(overlay.get("wanted", []), ["coverage_color"], "wanted uniforms")
	expect_true((overlay.get("gaps", []) as Array).is_empty(),
		"no uniform gaps: %s" % [overlay.get("gaps", [])])
	expect_true(is_equal_approx(float(overlay.get("mask_term_base", 0.0)), 0.6),
		"mask term base 0.6 (§5.6)")
	expect_true(is_equal_approx(float(overlay.get("mask_term_scale", 0.0)), 0.4),
		"mask term scale 0.4 (§5.6)")
	expect_eq(overlay.get("overlay_blend", ""), "SRCALPHA/INVSRCALPHA/ADD",
		"overlay blend (§5.6)")
	# Determinism: the same report hashes the same twice.
	var again: Dictionary = _report_or_skip()
	expect_eq(int(again.get("hash", -1)), int(report.get("hash", -2)),
		"report hash determinism")


func test_shadow_mask_material_builds() -> void:
	begin_test("test_shadow_mask_material_builds")
	var builder = _builder_or_skip()
	if builder == null:
		return
	var built: Dictionary = builder.build_shadow_mask_material(false)
	expect_true(bool(built.get("built", false)),
		"shadow material built: %s" % [built.get("reason", "")])
	expect_eq(built.get("kind", ""), "shader", "shadow material kind")
	expect_eq(built.get("family", ""), "ProjectedShadowMask", "shadow family")
	var material: Variant = built.get("material")
	expect_true(material is ShaderMaterial, "shadow material type")
	if not (material is ShaderMaterial):
		return
	var shader: Shader = (material as ShaderMaterial).get_shader()
	expect_eq(shader.resource_path, SHADOW_SHADER_PATH, "jc_shadow_mask shader path")
	# coverage_color black by default; white for the white writers (§5.6).
	var coverage: Vector3 = (material as ShaderMaterial).get_shader_parameter("coverage_color")
	expect_true(coverage.is_equal_approx(Vector3(0.0, 0.0, 0.0)), "black coverage")
	# The shader declares exactly one uniform and the material sets it.
	expect_eq(shader.get_shader_uniform_list().size(), 1, "one declared uniform")
	expect_eq((material as ShaderMaterial).get_meta("caster_side"), "true",
		"caster-side meta")
	var white: Dictionary = builder.build_shadow_mask_material(true)
	var white_material: Variant = white.get("material")
	expect_true(white_material is ShaderMaterial, "white writer material")
	if white_material is ShaderMaterial:
		var white_coverage: Vector3 = (white_material as ShaderMaterial).get_shader_parameter(
			"coverage_color")
		expect_true(white_coverage.is_equal_approx(Vector3(1.0, 1.0, 1.0)),
			"white coverage")


func test_shadow_scene_nodes_and_toggle() -> void:
	begin_test("test_shadow_scene_nodes_and_toggle")
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCMaterialBuilder"):
		return
	var root = _main_scene_in_tree()
	if root == null:
		return
	# The mask pass: 1024^2 SubViewport with its own world.
	var viewport: SubViewport = root.shadow_viewport
	expect_true(viewport is SubViewport, "shadow viewport exists")
	if viewport is SubViewport:
		expect_eq(viewport.size, Vector2i(1024, 1024), "viewport 1024^2 (§5.6)")
		expect_true(viewport.own_world_3d, "mask world is separate")
	# The orthographic light camera.
	var camera: Camera3D = root.shadow_camera
	expect_true(camera is Camera3D, "shadow camera exists")
	if camera is Camera3D:
		expect_eq(camera.projection, Camera3D.PROJECTION_ORTHOGONAL, "orthographic camera")
		expect_true(camera.current, "mask camera is current in its viewport")
	# The caster root with the jc_shadow_mask override material.
	var caster_root: Node3D = root.shadow_caster_root
	expect_true(caster_root is Node3D, "caster root exists")
	if caster_root is Node3D:
		var casters: int = caster_root.get_child_count()
		expect_true(casters >= 6, "caster proxies (5 kinds + white writer), got %d" % casters)
		var first := caster_root.get_child(0) as MeshInstance3D
		expect_true(first is MeshInstance3D, "caster is a MeshInstance3D")
		if first is MeshInstance3D:
			var override: Variant = first.material_override
			expect_true(override is ShaderMaterial, "caster override material")
			if override is ShaderMaterial:
				expect_eq((override as ShaderMaterial).get_shader().resource_path,
					SHADOW_SHADER_PATH, "caster uses jc_shadow_mask")
	# The HUD overlay composite (multiply) shows the mask texture.
	var overlay: TextureRect = root.shadow_overlay
	expect_true(overlay is TextureRect, "HUD shadow overlay exists")
	if overlay is TextureRect:
		expect_true(overlay.texture is Texture2D, "overlay shows the mask texture")
		var composite: Variant = overlay.material
		expect_true(composite is CanvasItemMaterial, "overlay composite material")
		if composite is CanvasItemMaterial:
			expect_eq((composite as CanvasItemMaterial).blend_mode,
				CanvasItemMaterial.BLEND_MODE_MUL, "overlay multiplies")
	# A/B toggle: opt-in default (§5.6), on renders, off stops.
	expect_false(root.shadow_enabled, "shadow A/B defaults off (opt-in §5.6)")
	if viewport is SubViewport:
		expect_eq(viewport.render_target_update_mode, SubViewport.UPDATE_DISABLED,
			"disabled viewport does not render")
	root.set_shadow_enabled(true)
	expect_true(root.shadow_enabled, "A/B on")
	if viewport is SubViewport:
		expect_eq(viewport.render_target_update_mode, SubViewport.UPDATE_ALWAYS,
			"enabled viewport renders")
	if overlay is TextureRect:
		expect_true(overlay.visible, "overlay visible when enabled")
	root.set_shadow_enabled(false)
	if overlay is TextureRect:
		expect_false(overlay.visible, "overlay hidden when disabled")
	# The mask texture is available for the terrain-detail overlay sampler.
	expect_true(root.shadow_mask_texture() is Texture2D, "mask texture accessor")
	scene_tree.root.remove_child(root)
	root.free()


func test_shadow_follow_update() -> void:
	begin_test("test_shadow_follow_update")
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCMaterialBuilder"):
		return
	var root = _main_scene_in_tree()
	if root == null:
		return
	# Put the gameplay camera at the captured frame-4230 eye: the box centre
	# reproduces the captured centre exactly (the follow rule's identity).
	root.camera.global_position = CAPTURED_EYE
	root.set_shadow_enabled(true)
	root._update_shadow_mask()
	expect_true(root.shadow_centre.is_equal_approx(CAPTURED_CENTRE),
		"captured eye -> captured centre, got %s" % [root.shadow_centre])
	# The light camera sits half the depth along to-sun from the centre.
	var report: Dictionary = root.shadow_report
	var to_sun := _vec3(report.get("light", {}).get("to_sun", [])).normalized()
	var distance: float = float(report.get("projection", {}).get("eye_distance_m", 0.0))
	if root.shadow_camera != null:
		var expected: Vector3 = CAPTURED_CENTRE + to_sun * distance
		expect_true(root.shadow_camera.global_position.is_equal_approx(expected),
			"light camera at centre + to_sun*depth/2")
	# One 64 m cell over in X moves the box by exactly 64 m.
	root.camera.global_position = CAPTURED_EYE + Vector3(64.0, 0.0, 0.0)
	root._update_shadow_mask()
	expect_true(is_equal_approx(root.shadow_centre.x, CAPTURED_CENTRE.x + 64.0),
		"64 m cell follow, got %s" % [root.shadow_centre.x])
	# Same cell: no X/Z movement.
	var before: Vector3 = root.shadow_centre
	root.camera.global_position = CAPTURED_EYE + Vector3(65.0, 0.0, 0.0)
	root._update_shadow_mask()
	expect_true(root.shadow_centre.is_equal_approx(before), "same cell keeps the centre")
	# The bridge helper is the single source of the rule.
	var bridge = _bridge_or_skip()
	if bridge != null:
		expect_true(bridge.shadow_follow_centre(CAPTURED_EYE).is_equal_approx(
			CAPTURED_CENTRE), "bridge follow helper matches the captured cell")
		var uv: Vector3 = bridge.shadow_receiver_uv(CAPTURED_CENTRE)
		expect_true(absf(uv.x - 0.5) < 0.01 and absf(uv.y - 0.5) < 0.01,
			"receiver UV at the box centre ~ (0.5, 0.5), got %s" % [uv])
	scene_tree.root.remove_child(root)
	root.free()


func test_shadow_headless_safe() -> void:
	begin_test("test_shadow_headless_safe")
	var previous: String = set_game_root("")
	# Bare root without a scene: no World3D/HudLayer -> the shadow path skips,
	# never crashes; the free path is a guarded no-op.
	var bare := JCGameRoot.new()
	bare.initialize()
	bare._create_shadow_mask()
	expect_true(bare.shadow_viewport == null, "no mask pass without World3D")
	bare.set_shadow_enabled(true)
	bare._update_shadow_mask()
	bare._free_shadow_mask()
	bare.free()
	# Main scene under the headless dummy renderer: building + stepping the
	# mask pass must not crash (pixels are frontend-verified).
	if ClassDB.class_exists("JCGameBridge") and ClassDB.class_exists("JCMaterialBuilder"):
		var root = _main_scene_in_tree()
		if root != null:
			root.set_shadow_enabled(true)
			for _index: int in range(3):
				root._physics_process(JCGameRoot.FIXED_DT)
			root._update_shadow_mask()
			expect_true(root.shadow_viewport != null, "headless mask pass exists")
			scene_tree.root.remove_child(root)
			root.free()
	set_game_root(previous)
