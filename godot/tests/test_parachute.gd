extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W4.4 parachute presentation seam (freefall/parachute visuals
## + flight HUD): the snapshot flight shape, the canopy build (synthetic RBMDL
## + the decoded archive record), the procedural cloth texture and the HUD
## label. Headless and install-free where possible; the extension-gated tests
## return early when the binary is absent (run_tests.gd contract), and the
## corpus test skips itself when JC_GAME_ROOT is unset. Synthetic fixtures
## only — no original assets except the opt-in corpus case, no wall clock.

## The unit cube fixture (the extension smoke's writer, ported): an outward-
## CCW GenericInterleaved24 cube with one Diffuse material — the smallest
## RBMDL JCMeshBridge builds.
const CUBE_POSITIONS := [
	[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
	[0.0, 0.0, 1.0], [1.0, 0.0, 1.0], [1.0, 1.0, 1.0], [0.0, 1.0, 1.0],
]
const CUBE_OUTWARD := [
	0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
	1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
]


# --- little-endian fixture writers (ported from tests/cpp/extension_smoke) -----

func _f32_bits(value: float) -> int:
	match value:
		0.0:
			return 0x00000000
		1.0:
			return 0x3F800000
		-1.0:
			return 0xBF800000
	return 0


func _put_u8(bytes: PackedByteArray, value: int) -> void:
	bytes.push_back(value & 0xFF)


func _put_u16(bytes: PackedByteArray, value: int) -> void:
	_put_u8(bytes, value)
	_put_u8(bytes, (value >> 8) & 0xFF)


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	for shift in range(0, 32, 8):
		_put_u8(bytes, (value >> shift) & 0xFF)


func _put_f32(bytes: PackedByteArray, value: float) -> void:
	_put_u32(bytes, _f32_bits(value))


func _put_str(bytes: PackedByteArray, text: String) -> void:
	_put_u32(bytes, text.length())
	bytes.append_array(text.to_utf8_buffer())


func _canopy_cube_bytes() -> PackedByteArray:
	var bytes := PackedByteArray()
	# Header: format version, RBMDL, lod, flags, unknown_11, bounds, materials.
	_put_u32(bytes, 5)
	bytes.append_array("RBMDL".to_utf8_buffer())
	_put_u32(bytes, 1)
	_put_u32(bytes, 3)
	_put_u32(bytes, 1)
	for axis in range(3):
		_put_f32(bytes, -1.0)
	for axis in range(3):
		_put_f32(bytes, 1.0)
	_put_u32(bytes, 1)  # material count
	# Material prefix: name, four texture slots, twelve constants, four
	# constants, opacity.
	_put_str(bytes, "Diffuse")
	_put_str(bytes, "a.dds")
	_put_str(bytes, "")
	_put_str(bytes, "")
	_put_str(bytes, "")
	for i in range(12):
		_put_f32(bytes, 1.0)
	for i in range(4):
		_put_f32(bytes, 0.0)
	_put_f32(bytes, 1.0)  # opacity
	# Cube block: primitive, vertex count, positions + normals + uvs, tail,
	# index count, outward-CCW indices, sentinel.
	_put_u32(bytes, 3)
	_put_u32(bytes, 8)
	for position in CUBE_POSITIONS:
		_put_f32(bytes, position[0])
		_put_f32(bytes, position[1])
		_put_f32(bytes, position[2])
		bytes.append_array(PackedByteArray([255, 128, 0, 0]))  # encoded normal
		_put_f32(bytes, 0.0)  # uv
		_put_f32(bytes, 0.0)
	_put_u32(bytes, 0xDEADBEEF)  # material tail
	_put_u32(bytes, 36)
	for i in range(0, 36, 3):
		_put_u16(bytes, CUBE_OUTWARD[i])
		_put_u16(bytes, CUBE_OUTWARD[i + 1])
		_put_u16(bytes, CUBE_OUTWARD[i + 2])
	_put_u32(bytes, 0x89ABCDEF)  # sentinel
	return bytes


# --- scene fixtures ---------------------------------------------------------------

## A game root with the scene-node references its consumers expect (World3D,
## PlayerRig + Camera, HudLayer) — the main.tscn shape, built bare.
func _flight_scene_root() -> Node:
	var root := JCGameRoot.new()
	var world := Node3D.new()
	world.name = "World3D"
	root.add_child(world)
	var rig := Node3D.new()
	rig.name = "PlayerRig"
	root.add_child(rig)
	var cam := Camera3D.new()
	cam.name = "Camera"
	rig.add_child(cam)
	var hud := CanvasLayer.new()
	hud.name = "HudLayer"
	root.add_child(hud)
	return root


func _canopy_texture_image(canopy: MeshInstance3D) -> Image:
	if canopy == null:
		return null
	var mesh: Mesh = canopy.mesh
	if mesh == null or mesh.get_surface_count() == 0:
		return null
	var material := mesh.surface_get_material(0) as StandardMaterial3D
	if material == null or material.albedo_texture == null:
		return null
	return material.albedo_texture.get_image()


# --- the snapshot flight shape -----------------------------------------------------

func test_flight_snapshot_shape_via_bridge() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return  # extension not loaded; nothing to test
	var bridge := ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null:
		return
	var booted: Dictionary = bridge.boot("")
	if booted.get("disposition", "") != "ok":
		return  # boot failure is the bridge suite's concern
	var flight: Variant = (bridge.snapshot() as Dictionary).get("flight", null)
	if not (flight is Dictionary):
		fail("snapshot carries a flight Dictionary")
		return
	var dictionary: Dictionary = flight
	for key: String in ["active", "phase", "phase_name", "altitude_agl", "speed",
			"deploy_prompt", "canopy_open", "phase_time", "turn", "braking",
			"state_hash"]:
		expect_true(dictionary.has(key), "flight snapshot carries %s" % key)
	expect_eq(dictionary.get("active", true), false, "no flight is inactive")
	expect_eq(dictionary.get("phase", -1), 0, "the resting phase is Grounded (0)")
	expect_eq(dictionary.get("phase_name", ""), "ground", "the resting phase name")
	expect_eq(dictionary.get("canopy_open", true), false, "no canopy without a flight")
	expect_eq(dictionary.get("deploy_prompt", true), false, "no deploy prompt without a flight")


# --- the canopy build seam ----------------------------------------------------------

func test_canopy_build_is_skipped_without_content() -> void:
	var previous: String = set_game_root("")
	var root := _flight_scene_root()
	root.initialize()
	var report: Dictionary = root.build_canopy()
	expect_eq(report.get("disposition", ""), "skipped",
			"no bytes and no content: a labelled skip, never a crash")
	expect_eq(root.canopy_instance, null, "a skipped build attaches nothing")
	root.free()
	set_game_root(previous)


func test_canopy_build_from_synthetic_rbm() -> void:
	if not ClassDB.class_exists("JCMeshBridge"):
		return  # extension not loaded; nothing to test
	var root := _flight_scene_root()
	root.initialize()
	var report: Dictionary = root.build_canopy(_canopy_cube_bytes())
	expect_eq(report.get("disposition", ""), "ok", "synthetic RBMDL builds the canopy")
	var canopy: MeshInstance3D = root.canopy_instance
	if canopy == null:
		fail("build ok but no canopy instance")
		root.free()
		return
	expect_eq(canopy.get_parent(), root.world_3d, "the canopy rides under World3D")
	expect_eq(canopy.visible, false, "the canopy starts hidden (the snapshot shows it)")
	expect_eq(canopy.name, JCGameRoot.CANOPY_NODE_NAME, "the canopy node name")
	expect_eq(report.get("texture_provenance", ""), "procedural",
			"the cloth texture is labelled procedural (original pixels NOT decoded)")
	expect_not_empty(str(report.get("texture_note", "")), "the texture note names the source")
	expect_true(int(report.get("surface_count", 0)) >= 1, "the canopy mesh has surfaces")
	var image := _canopy_texture_image(canopy)
	if image == null:
		fail("the canopy surface carries the procedural albedo texture")
	else:
		expect_eq(image.get_width(), JCGameRoot.CANOPY_TEXTURE_SIZE, "texture width")
		expect_eq(image.get_height(), JCGameRoot.CANOPY_TEXTURE_SIZE, "texture height")
	root.free()


func test_canopy_texture_is_deterministic_and_patterned() -> void:
	if not ClassDB.class_exists("JCMeshBridge"):
		return  # extension not loaded; nothing to test
	var first := _flight_scene_root()
	var second := _flight_scene_root()
	first.initialize()
	second.initialize()
	var bytes := _canopy_cube_bytes()
	first.build_canopy(bytes)
	second.build_canopy(bytes)
	var image_first := _canopy_texture_image(first.canopy_instance)
	var image_second := _canopy_texture_image(second.canopy_instance)
	if image_first == null or image_second == null:
		fail("both builds carry the procedural texture")
		first.free()
		second.free()
		return
	# Determinism: two identical builds give identical pixels (no clock, no RNG).
	for point in [Vector2i(16, 16), Vector2i(48, 48), Vector2i(0, 0), Vector2i(127, 127)]:
		expect_eq(image_first.get_pixel(point.x, point.y),
				image_second.get_pixel(point.x, point.y),
				"pixel (%d,%d) matches across builds" % [point.x, point.y])
	# Pattern: the 4x4 checker panels differ, seams are darker, alpha holds.
	var panel_a: Color = image_first.get_pixel(16, 16)  # quadrant (0,0): shade 0.72
	var panel_b: Color = image_first.get_pixel(16, 48)  # quadrant (0,1): shade 1.0
	var seam: Color = image_first.get_pixel(0, 0)       # panel border: darker
	expect_ne(panel_a, panel_b, "adjacent checker panels shade differently")
	expect_true(seam.r < panel_a.r, "the seam pixel is darker than the panel")
	expect_true(absf(panel_a.a - JCGameRoot.CANOPY_COLOR.a) < 0.005,
			"the texture keeps the canopy alpha (8-bit quantization aside)")
	first.free()
	second.free()


func test_canopy_hidden_when_flight_inactive() -> void:
	if not ClassDB.class_exists("JCMeshBridge"):
		return  # extension not loaded; nothing to test
	var root := _flight_scene_root()
	root.initialize()
	root.build_canopy(_canopy_cube_bytes())
	if root.canopy_instance == null:
		fail("synthetic canopy build failed")
		root.free()
		return
	root.canopy_instance.visible = true
	root.last_snapshot = {
		"player": {"position": [10.0, 20.0, 30.0]},
		"flight": {"active": false, "phase": 0, "phase_name": "ground",
				"altitude_agl": 0.0, "speed": 0.0, "deploy_prompt": false,
				"canopy_open": false, "state_hash": 0},
	}
	root._drive_flight_visuals()
	expect_eq(root.canopy_instance.visible, false, "inactive flight hides the canopy")
	expect_eq(root.flight_hud, null, "no HudLayer text without an active flight")
	root.free()


# --- the flight HUD seam -------------------------------------------------------------

func test_flight_hud_renders_from_snapshot() -> void:
	var root := _flight_scene_root()
	root.initialize()
	root.update_flight_hud({
		"active": true, "phase": 3, "phase_name": "gliding",
		"altitude_agl": 123.4, "speed": 11.2, "deploy_prompt": false,
		"canopy_open": true, "state_hash": 7,
	})
	var hud: Label = root.flight_hud
	if hud == null:
		fail("an active flight renders the HUD label under HudLayer")
		root.free()
		return
	expect_eq(hud.name, JCGameRoot.FLIGHT_HUD_NODE_NAME, "the HUD node name")
	expect_eq(hud.text, "GLIDING  ALT 123 M  SPD 11 M/S", "the gliding read-out line")
	# The deploy prompt appears only while freefalling without a canopy.
	root.update_flight_hud({
		"active": true, "phase": 1, "phase_name": "freefall",
		"altitude_agl": 800.0, "speed": 45.0, "deploy_prompt": true,
		"canopy_open": false, "state_hash": 8,
	})
	expect_eq(hud.text, "FREEFALL  ALT 800 M  SPD 45 M/S\nDEPLOY PARACHUTE [E]",
			"the freefall read-out with the deploy prompt")
	# Inactive flight clears the label.
	root.update_flight_hud({
		"active": false, "phase": 0, "phase_name": "ground",
		"altitude_agl": 0.0, "speed": 0.0, "deploy_prompt": false,
		"canopy_open": false, "state_hash": 0,
	})
	expect_eq(hud.text, "", "inactive flight clears the HUD")
	root.free()


func test_drive_flight_visuals_without_flight_field_is_noop() -> void:
	var root := JCGameRoot.new()
	root.initialize()
	root._drive_flight_visuals()  # empty last_snapshot: no flight field
	expect_eq(root.canopy_instance, null, "no flight field: no canopy")
	expect_eq(root.flight_hud, null, "no flight field: no HUD")
	root.free()


# --- the corpus canopy record (opt-in) -----------------------------------------------

func test_canopy_record_resolves_from_corpus() -> void:
	if OS.get_environment("JC_GAME_ROOT") == "":
		return  # corpus-gated; the synthetic build covers the no-install path
	if not ClassDB.class_exists("JCMeshBridge"):
		return  # extension not loaded; nothing to test
	var root := _flight_scene_root()
	root.initialize()  # JC_GAME_ROOT resolves the installation through the bridge
	var report: Dictionary = root.build_canopy()
	if report.get("disposition", "") != "ok":
		fail("the canopy RBMDL record %d resolves from the corpus" % JCGameRoot.CANOPY_RBM_RECORD_ID)
		root.free()
		return
	expect_true(str(report.get("source", "")).contains(str(JCGameRoot.CANOPY_RBM_RECORD_ID)),
			"the canopy source names the decoded record id")
	expect_eq(report.get("texture_provenance", ""), "procedural",
			"the corpus canopy keeps the labelled procedural texture")
	if root.canopy_instance == null:
		fail("the corpus canopy attaches an instance")
	root.free()
