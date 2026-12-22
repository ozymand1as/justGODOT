extends "res://tests/test_case.gd"

const JCHudLayer = preload("res://scripts/hud_layer.gd")
const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W9.4 minimap render (godot/scripts/hud_layer.gd) and the
## bridge report (JCGameBridge.minimap_state):
##  - the minimap subtree: clipped map root, ocean base, raster, icon layer,
##    the compass needle and the player arrow on the decoded map_icon element;
##  - a synthetic frame: icons placed at their viewport pixel rects (relative
##    to the minimap), draw order = child order, rotation applied, arrow
##    centred/rotated, north needle angle;
##  - missing art -> labelled placeholder (never null);
##  - the game_root update_minimap seam;
##  - the bridge plan shape without content and the opt-in corpus census.
##
## The HudLayer tests are pure GDScript. The bridge tests need the native
## extension (ClassDB class JCGameBridge) and return early without it; the
## corpus test also needs JC_GAME_ROOT.


func _hud() -> JCHudLayer:
	var hud := JCHudLayer.new()
	hud.ensure_built()
	hud.apply_layout(Vector2i(1280, 720))
	return hud


func _art_texture() -> ImageTexture:
	var image := Image.create(2, 2, false, Image.FORMAT_RGBA8)
	image.fill(Color(1, 0, 1, 1))
	return ImageTexture.create_from_image(image)


func _frame(icons: Array) -> Dictionary:
	return {
		"minimap": {"x": 100, "y": 20, "w": 100, "h": 80},
		"zoom_z": 0.5,
		"radius_m": 458.75,
		"rotation_rad": 1.5,
		"icon_y_up": true,
		"north": [0.0, 1.0],
		"player_arrow_rotation_rad": 0.0,
		"icons": icons,
	}


## --- W9.4 nodes --------------------------------------------------------------------


func test_minimap_subtree_exists() -> void:
	var hud := _hud()
	var minimap := hud.elements["minimap"] as Control
	var clip := minimap.get_node_or_null("MapClip") as Control
	expect_true(clip != null, "the clipped map root exists")
	if clip != null:
		expect_true(clip.clip_contents, "the map root clips its children")
		expect_true(clip.get_node_or_null("Ocean") is ColorRect, "the decoded ocean base exists")
		expect_true(clip.get_node_or_null("Raster") is TextureRect, "the rotating raster exists")
		expect_true(clip.get_node_or_null("IconLayer") is Control, "the icon layer exists")
	var compass := hud.elements["compass"] as Control
	expect_true(compass.get_node_or_null("Needle") is TextureRect, "the compass needle exists")
	var arrow := hud.elements["map_icon"] as Control
	expect_true(arrow.get_node_or_null("Art") is TextureRect, "the player arrow art exists")
	hud.free()


func test_apply_minimap_places_icons_in_draw_order() -> void:
	var hud := _hud()
	var texture := _art_texture()
	hud.art_textures = {"pda_icon_objective.dds": texture}
	hud.apply_minimap(_frame([
		{"category": "objective", "icon_index": 176, "icon_name": "icon_objective",
			"texture": "gui\\pda_icon_objective.dds", "placeholder": false,
			"rect": {"x": 110, "y": 30, "w": 8, "h": 6}, "draw_order": -1.0, "draw_rank": 0},
		{"category": "interest", "icon_index": 172, "icon_name": "icon_interestpoint_1",
			"texture": "", "placeholder": true,
			"rect": {"x": 150, "y": 60, "w": 4, "h": 3}, "draw_order": 0.0, "draw_rank": 1},
	]))
	var icons := (hud.elements["minimap"].get_node("MapClip").get_node("IconLayer")) as Control
	expect_eq(icons.get_child_count(), 2, "one node per placed icon")
	var first := icons.get_child(0) as TextureRect
	var second := icons.get_child(1) as TextureRect
	expect_eq(first.name, "Icon0", "draw rank 0 is the first child")
	expect_eq(second.name, "Icon1", "draw rank 1 is the second child")
	expect_true(first.texture == texture, "resolved art is used verbatim")
	expect_eq(String(first.get_meta("provenance", "")), "decoded", "resolved art is decoded")
	# The bridge rect is viewport-absolute; the node is minimap-relative.
	expect_eq(first.position, Vector2(10, 10), "icon x/y relative to the minimap")
	expect_eq(first.size, Vector2(8, 6), "icon size from the bridge rect")
	expect_eq(String(second.get_meta("provenance", "")), "fallback",
			"missing icon art is a labelled placeholder")
	expect_true(second.texture != null, "a placeholder texture is never null")
	hud.free()


func test_apply_minimap_rotates_raster_arrow_and_needle() -> void:
	var hud := _hud()
	var frame := _frame([])
	frame["north"] = [-1.0, 0.0]
	hud.apply_minimap(frame)
	var raster := hud.elements["minimap"].get_node("MapClip/Raster") as TextureRect
	expect_true(absf(raster.rotation) < 0.0001, "the gradient strip stays in screen space")
	expect_true(raster.material is CanvasItemMaterial, "the strip has a canvas material")
	if raster.material is CanvasItemMaterial:
		expect_eq((raster.material as CanvasItemMaterial).blend_mode,
			CanvasItemMaterial.BLEND_MODE_ADD, "the strip is additive over the map")
	var bake := hud.elements["minimap"].get_node("MapClip/Bake") as TextureRect
	expect_true(absf(bake.rotation - 1.5) < 0.0001, "the map raster follows the map rotation")
	expect_eq(bake.pivot_offset, bake.size * 0.5, "the map raster rotates about its centre")
	var arrow := hud.elements["map_icon"] as Control
	expect_eq(arrow.size, Vector2(20, 20), "arrow is 0.20 * minimap width")
	expect_eq(arrow.position, Vector2(100 + 50 - 10, 20 + 50 - 10), "arrow is centred on the map square")
	expect_true(absf(arrow.rotation) < 0.0001, "heading-up keeps the arrow up")
	var needle := hud.elements["compass"].get_node("Needle") as Control
	expect_true(absf(needle.rotation - atan2(-1.0, 0.0)) < 0.0001, "needle follows the north vector")
	hud.free()


func test_apply_minimap_empty_frame_is_a_no_op() -> void:
	var hud := _hud()
	hud.apply_minimap({})
	var icons := (hud.elements["minimap"].get_node("MapClip").get_node("IconLayer")) as Control
	expect_eq(icons.get_child_count(), 0, "no icon without a frame")
	hud.free()


## --- game_root seam ----------------------------------------------------------------


func test_game_root_update_minimap_seam() -> void:
	var root := JCGameRoot.new()
	var canvas := CanvasLayer.new()
	root.add_child(canvas)
	root.hud_layer = canvas
	root.update_minimap(_frame([
		{"category": "objective", "icon_index": 176, "icon_name": "icon_objective",
			"texture": "", "placeholder": true,
			"rect": {"x": 120, "y": 40, "w": 6, "h": 6}, "draw_order": 0.0, "draw_rank": 0},
	]))
	expect_true(root.hud_control != null, "the minimap seam builds the HUD layer")
	if root.hud_control != null:
		var icons := (root.hud_control.elements["minimap"].get_node("MapClip/IconLayer")) as Control
		expect_eq(icons.get_child_count(), 1, "the seam forwards the frame")
	root.shutdown()
	root.free()


## --- bridge report -----------------------------------------------------------------


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func test_bridge_minimap_state_without_content() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var report: Dictionary = bridge.minimap_state({})
	for key: String in ["hash", "content", "icon_type_count", "icons", "categories", "raster",
			"art", "icon_art_present", "provenance", "frame", "error"]:
		expect_true(report.has(key), "minimap report has %s" % key)
	expect_false(bool(report.get("content", true)), "no content service")
	expect_eq(int(report.get("icon_type_count", -1)), 0, "no icon types without content")
	expect_eq((report.get("categories", []) as Array).size(), 4, "four category rows")
	expect_eq(((report.get("raster", {}) as Dictionary).get("layers", []) as Array).size(), 6,
			"six raster layers")
	expect_true(int(report.get("hash", 0)) != 0, "the plan hash is non-zero")
	var frame: Dictionary = report.get("frame", {})
	expect_false(frame.is_empty(), "the default frame still composes")
	expect_eq(int(frame.get("icon_count", -1)), 0, "no icons without markers")
	expect_eq(float(frame.get("zoom_z", 0.0)), 0.5, "the decoded ctor default zoom")
	var minimap: Dictionary = frame.get("minimap", {})
	expect_eq(int(minimap.get("x", 0)), 1119, "decoded minimap x at 1280x720")
	expect_eq(int(minimap.get("y", 0)), 7, "decoded minimap y at 1280x720")
	expect_eq(int(minimap.get("w", 0)), 143, "decoded minimap w at 1280x720")
	expect_eq(int(minimap.get("h", 0)), 115, "decoded minimap h at 1280x720")
	expect_true((report.get("error", {}) as Dictionary).is_empty(), "no compose error")
	var provenance: Dictionary = report.get("provenance", {})
	expect_eq(int(provenance.get("decoded", 0)), 6, "2 category rows + 4 decoded raster layers")
	expect_eq(int(provenance.get("native", 0)), 4, "2 native category rows + 2 raster layers")
	# The C5 world-data bake is opt-in and still bakes without content: no
	# sources -> the ocean base only, four layer rows, a non-zero hash.
	var bake_report: Dictionary = bridge.minimap_state({"bake": true}).get("bake", {})
	expect_true(bool(bake_report.get("enabled", false)), "the bake is requested")
	expect_true(int(bake_report.get("hash", 0)) != 0, "the bake hash is non-zero")
	expect_eq((bake_report.get("layers", []) as Array).size(), 4, "four bake layers")
	expect_eq(String(bake_report.get("heightfield", "")), "missing", "no content, no heightfield")


func test_bridge_minimap_state_with_corpus() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var root: String = JCAssetManifest.game_root_from_environment()
	if root.is_empty():
		return # corpus-skip: no installation in this environment
	var booted: Dictionary = bridge.boot(root)
	expect_eq(String(booted.get("disposition", "")), "ok", "boot over the installation")
	var report: Dictionary = bridge.minimap_state({
		"player": {"position": [14804.621, 121.016, -13790.724], "velocity": [0.0, 0.0, 4.0]},
		"heading": 0.0,
		"dt": 0.0,
		"zoom_z": 0.3000006,
		"markers": [{"category": "objective", "icon": "icon_briefing",
			"position": Vector3(14683.808, 72.330, -13809.629)}],
	})
	expect_eq(int(report.get("icon_type_count", 0)), 25, "25 map icon types")
	var icons: Array = report.get("icons", [])
	expect_eq(icons.size(), 25, "the draw-ordered table has 25 rows")
	var roles: Dictionary = {}
	for row: Dictionary in icons:
		roles[String(row.get("role", ""))] = int(roles.get(String(row.get("role", "")), 0)) + 1
	expect_eq(int(roles.get("objective", 0)), 1, "one objective icon type")
	expect_eq(int(roles.get("briefing", 0)), 1, "one briefing icon type")
	expect_true(int(roles.get("interest", 0)) > 0, "interest icon types exist")
	expect_eq(int(report.get("icon_art_present", 0)), 25, "every icon texture resolves")
	var frame: Dictionary = report.get("frame", {})
	expect_eq(int(frame.get("icon_count", 0)), 1, "the briefing marker places")
	var placed: Array = frame.get("icons", [])
	if placed.size() == 1:
		var row: Dictionary = placed[0]
		expect_eq(String(row.get("category", "")), "objective", "the marker category")
		expect_false(bool(row.get("placeholder", true)), "the briefing icon resolves")
		expect_true(String(row.get("texture", "")).contains("pda_icon_briefing.dds"),
				"the briefing texture is used")
		expect_true(absf(float(frame.get("radius_m", 0.0))
				- 0.112 * 0.5 * 4096.0 / 0.3000006) < 0.01, "the decoded radius formula")
