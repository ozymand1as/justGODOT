extends "res://tests/test_case.gd"

## Tests for the W9.1 HUD data/art bridge (src/extension/hud_art_bridge.hpp):
## the plan report shape and provenance counts, the pure element table, the
## .abc -> bitmap FontFile builder (synthetic metrics + synthetic atlas),
## AtlasTexture/placeholder helpers, the no-content bridge paths and the
## opt-in corpus resolution when JC_GAME_ROOT points at an installation.
##
## The suite needs the native extension (ClassDB class JCHudArt). When it is
## not loaded (a bare CI checkout) every test returns early: the pure-GDScript
## skeleton stays testable without the binary (run_tests.gd contract).


func _hud_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCHudArt"):
		return null
	return ClassDB.instantiate("JCHudArt") as RefCounted


## A synthetic .abc table: one sentinel record plus one record per code.
## Records are (u0, v0, u1, v1, bearing, width, height, aux) in atlas pixels.
func _abc_bytes(line_height: float, codes: Array, records: Array, atlas_size: Vector2i) -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.resize(28 + codes.size() * 2 + (records.size()) * 24)
	var offset := 0
	bytes.encode_u32(offset, 5)  # version
	offset += 4
	bytes.encode_float(offset, line_height)
	offset += 4
	bytes.encode_float(offset, 1.0)  # field1
	offset += 4
	bytes.encode_float(offset, 2.0)  # field2
	offset += 4
	bytes.encode_float(offset, line_height - 3.0)  # field3
	offset += 4
	bytes.encode_u32(offset, codes.size())
	offset += 4
	for code: int in codes:
		bytes.encode_u16(offset, code)
		offset += 2
	bytes.encode_u32(offset, records.size())
	offset += 4
	for record: Array in records:
		var x: float = float(record[0])
		var y: float = float(record[1])
		var w: float = float(record[2])
		var h: float = float(record[3])
		bytes.encode_float(offset, x / float(atlas_size.x))
		offset += 4
		bytes.encode_float(offset, y / float(atlas_size.y))
		offset += 4
		bytes.encode_float(offset, (x + w) / float(atlas_size.x))
		offset += 4
		bytes.encode_float(offset, (y + h) / float(atlas_size.y))
		offset += 4
		var bearing: int = int(record[4]) if record.size() > 4 else 0
		bytes.encode_u16(offset, bearing & 0xFFFF)
		offset += 2
		bytes.encode_u16(offset, int(w))
		offset += 2
		bytes.encode_u16(offset, int(h))
		offset += 2
		bytes.encode_u16(offset, 0)
		offset += 2
	return bytes


func _atlas_texture(width: int, height: int) -> ImageTexture:
	var image := Image.create(width, height, false, Image.FORMAT_RGBA8)
	image.fill(Color(1, 1, 1, 1))
	return ImageTexture.create_from_image(image)


## --- plan report ---------------------------------------------------------------


func test_plan_report_shape() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var report: Dictionary = hud.plan_report()
	for key: String in ["hash", "element_count", "elements", "icon_type_count", "icon_types",
			"font_count", "fonts", "gui", "content", "art", "census", "provenance"]:
		expect_true(report.has(key), "plan report has %s" % key)
	expect_eq(int(report.get("element_count", 0)), 20, "one row per element id")
	expect_eq((report.get("elements", []) as Array).size(), 20, "element array size")
	expect_false(bool(report.get("content", true)), "no content without an install root")
	var gui: Dictionary = report.get("gui", {})
	expect_false(bool(gui.get("decoded", true)), "no gui records without content")
	expect_eq(int(report.get("icon_type_count", -1)), 0, "no icon types without content")
	expect_eq(int(report.get("font_count", -1)), 0, "no fonts without content")
	# The pure table has 34 unique art references, all unresolved.
	var census: Dictionary = report.get("census", {})
	expect_eq(int(census.get("art_refs", 0)), 34, "art refs")
	expect_eq(int(census.get("resolved", -1)), 0, "nothing resolves without content")
	expect_eq(int(census.get("missing", 0)), 34, "all missing")
	expect_eq(int(census.get("placeholders", 0)), 34, "all placeholders")
	expect_true(int(report.get("hash", 0)) != 0, "canonical hash is non-zero")


func test_plan_report_elements_carry_provenance() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var report: Dictionary = hud.plan_report()
	var elements: Array = report.get("elements", [])
	var names: Array[String] = []
	var decoded_rects := 0
	for row: Dictionary in elements:
		expect_true(row.has("name"), "row name")
		expect_true(row.has("rect_source"), "row rect source")
		expect_true(row.has("rect_provenance"), "row rect provenance")
		expect_true(row.has("font_provenance"), "row font provenance")
		expect_true(row.has("text_slot"), "row text slot")
		expect_true(row.has("art"), "row art")
		names.append(String(row.get("name", "")))
		if String(row.get("rect_provenance", "")) == "decoded":
			decoded_rects += 1
			expect_true(String(row.get("rect_source", "none")) != "none",
					"a decoded rect names its layout source")
			expect_false(String(row.get("rect_evidence", "")).is_empty(), "decoded rect cites evidence")
	# Every row has a unique name; nine rows name a decoded layout source.
	var unique := {}
	for name: String in names:
		unique[name] = true
	expect_eq(unique.size(), names.size(), "element names are unique")
	expect_eq(decoded_rects, 9, "nine decoded rect rows")


func test_plan_report_is_deterministic() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var first: Dictionary = hud.plan_report()
	var second: Dictionary = hud.plan_report()
	expect_eq(int(first.get("hash", 0)), int(second.get("hash", 0)), "same hash across calls")
	var first_names: Array = []
	for row: Dictionary in first.get("elements", []):
		first_names.append(String(row.get("name", "")))
	var second_names: Array = []
	for row: Dictionary in second.get("elements", []):
		second_names.append(String(row.get("name", "")))
	expect_eq(first_names, second_names, "same element order across calls")


## --- bitmap font builder ---------------------------------------------------------


func test_font_from_metrics_builds_bitmap_font() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var atlas_size := Vector2i(256, 512)
	var metrics := _abc_bytes(24.0, [65, 66],
			[[0, 0, 0, 0], [8, 16, 6, 10], [16, 16, 5, 8]], atlas_size)
	var result: Dictionary = hud.font_from_metrics(_atlas_texture(atlas_size.x, atlas_size.y),
			metrics, "font_test.abc")
	expect_eq(String(result.get("disposition", "")), "ok", "synthetic metrics build")
	expect_true(result.get("font", null) is FontFile, "the result is a FontFile")
	expect_eq(int(result.get("glyphs", 0)), 2, "two ink glyphs")
	expect_eq(int(result.get("clamped", -1)), 0, "no clamped UVs")
	expect_eq(int(result.get("atlas_width", 0)), 256, "atlas width from the texture")
	expect_eq(int(result.get("atlas_height", 0)), 512, "atlas height from the texture")
	expect_true(absf(float(result.get("line_height", 0.0)) - 24.0) < 0.001, "line height")
	var font: FontFile = result.get("font")
	var extent: Vector2 = font.get_string_size("AB", HORIZONTAL_ALIGNMENT_LEFT, -1, 24)
	expect_true(extent.x > 0.0, "the bitmap font lays out text (width %f)" % extent.x)
	# has_char() stays false for a bitmap font built from glyph data alone (no
	# unicode range map), so it is not asserted; layout is the real check.



func test_font_from_metrics_clamps_authored_overflow() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var atlas_size := Vector2i(256, 512)
	# v1 beyond the atlas (the shipped font_hud_medium's four authored rows).
	var metrics := _abc_bytes(24.0, [65], [[0, 0, 0, 0], [8, 500, 6, 40]], atlas_size)
	var result: Dictionary = hud.font_from_metrics(_atlas_texture(atlas_size.x, atlas_size.y),
			metrics, "font_overflow.abc")
	expect_eq(String(result.get("disposition", "")), "ok", "overflowing metrics still build")
	expect_eq(int(result.get("clamped", 0)), 1, "one clamped glyph")


func test_font_from_metrics_error_paths() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var atlas := _atlas_texture(64, 64)
	var empty_result: Dictionary = hud.font_from_metrics(atlas, PackedByteArray(), "empty.abc")
	expect_eq(String(empty_result.get("disposition", "")), "error", "empty metrics rejected")
	expect_true(empty_result.get("font", null) == null, "no font on error")
	expect_false(String(empty_result.get("error", "")).is_empty(), "an error reason is reported")
	var metrics := _abc_bytes(16.0, [65], [[0, 0, 0, 0], [8, 8, 6, 6]], Vector2i(256, 256))
	var null_atlas: Dictionary = hud.font_from_metrics(null, metrics, "no_atlas.abc")
	expect_eq(String(null_atlas.get("disposition", "")), "error", "null atlas rejected")
	expect_true(null_atlas.get("font", null) == null, "no font without an atlas")


## --- texture helpers ------------------------------------------------------------


func test_atlas_texture_region() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var atlas := _atlas_texture(16, 16)
	var sub: Texture2D = hud.atlas_texture(atlas, Rect2(0, 0, 8, 8))
	expect_true(sub is AtlasTexture, "a region yields an AtlasTexture")
	if sub is AtlasTexture:
		expect_eq((sub as AtlasTexture).region, Rect2(0, 0, 8, 8), "region is kept")
	var whole: Texture2D = hud.atlas_texture(atlas, Rect2(0, 0, 0, 0))
	expect_true(whole == atlas, "an empty region returns the atlas unchanged")
	expect_true(hud.atlas_texture(null, Rect2(0, 0, 4, 4)) == null, "null atlas stays null")


func test_placeholder_texture_is_labelled() -> void:
	var hud := _hud_or_skip()
	if hud == null:
		return
	var placeholder: ImageTexture = hud.placeholder_texture(8, 8, Color(1, 0, 1, 1))
	expect_true(placeholder != null, "placeholder created")
	if placeholder == null:
		return
	expect_eq(placeholder.get_width(), 8, "placeholder width")
	expect_eq(placeholder.get_height(), 8, "placeholder height")
	expect_eq(String(placeholder.get_meta("provenance", "")), "fallback", "never original art")
	var image: Image = placeholder.get_image()
	expect_eq(image.get_pixel(0, 0), Color(0, 1, 0, 1), "border is the fill complement")
	expect_eq(image.get_pixel(4, 4), Color(1, 0, 1, 1), "interior is the fill colour")
	var clamped: ImageTexture = hud.placeholder_texture(0, 100000, Color(0, 0, 1, 1))
	expect_eq(clamped.get_width(), 1, "zero width clamps to 1")
	expect_eq(clamped.get_height(), 4096, "huge height clamps to 4096")


## --- bridge paths -----------------------------------------------------------------


func test_bridge_hud_plan_without_content() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var bridge: RefCounted = ClassDB.instantiate("JCGameBridge")
	var report: Dictionary = bridge.hud_plan()
	expect_false(bool(report.get("content", true)), "no content service")
	expect_eq(int(report.get("element_count", 0)), 20, "pure table still reported")
	var art: Array = report.get("art", [])
	expect_eq(art.size(), 34, "every art ref is reported")
	for row: Dictionary in art:
		expect_eq(String(row.get("status", "")), "missing", "unresolved without content")
		expect_true(bool(row.get("placeholder", false)), "placeholder policy applies")
	var skipped: Dictionary = bridge.hud_art()
	expect_eq(String(skipped.get("disposition", "")), "skipped", "no resources without content")
	expect_eq((skipped.get("textures", {}) as Dictionary).size(), 0, "no textures")


func test_bridge_hud_plan_and_art_with_corpus() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var root: String = JCAssetManifest.game_root_from_environment()
	if root.is_empty():
		return  # corpus-skip: no installation in this environment
	var bridge: RefCounted = ClassDB.instantiate("JCGameBridge")
	var booted: Dictionary = bridge.boot(root)
	expect_eq(String(booted.get("disposition", "")), "ok", "boot over the installation")
	var report: Dictionary = bridge.hud_plan()
	expect_true(bool(report.get("content", false)), "content service opened")
	var gui: Dictionary = report.get("gui", {})
	expect_true(bool(gui.get("decoded", false)), "gui_pc.bl decoded")
	expect_eq(int(report.get("icon_type_count", 0)), 25, "25 map icon types")
	expect_eq(int(report.get("font_count", 0)), 2, "both HUD fonts parse")
	var fonts: Array = report.get("fonts", [])
	for row: Dictionary in fonts:
		expect_true(bool(row.get("present", false)), "font %s present" % row.get("name", ""))
	var art: Dictionary = bridge.hud_art()
	expect_true(String(art.get("disposition", "")) in ["ok", "partial"], "art report built")
	expect_eq(int(art.get("font_count", 0)), 2, "two bitmap FontFiles built")
	var textures: Dictionary = art.get("textures", {})
	expect_true(textures.has("hud_minimap_mask.dds"), "minimap mask texture resolved")
	expect_true(textures.has("font_hud_medium.dds"), "font atlas texture resolved")
	for family: String in ["font_hud_medium", "font_pda_small"]:
		expect_true((art.get("fonts", {}) as Dictionary).get(family, null) is FontFile,
				"%s is a FontFile" % family)


func test_game_root_hud_art_accessors() -> void:
	var root: Node = preload("res://scripts/game_root.gd").new()
	var texture := _atlas_texture(4, 4)
	var font := FontFile.new()
	root.hud_art = {"textures": {"a.dds": texture}, "fonts": {"font_hud_medium": font}}
	expect_true(root.hud_texture("a.dds") == texture, "texture accessor hits")
	expect_true(root.hud_texture("b.dds") == null, "texture accessor misses to null")
	expect_true(root.hud_font("font_hud_medium") == font, "font accessor hits")
	expect_true(root.hud_font("font_pda_small") == null, "font accessor misses to null")
	root.free()
