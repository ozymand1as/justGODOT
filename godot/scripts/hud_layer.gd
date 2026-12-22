extends Control

## W9.2/W9.3 HUD node layer (playability plan W9.2 "HUD nodes" + W9.3 "HUD
## state").
##
## Contract:
##   Inputs: the W9.1 HUD art resources (art_textures: authored basename ->
##   Texture2D, fonts: family -> Font), the phase-12 snapshot blocks
##   (mission/command_state/flight/sequence.fade) and the deterministic integer
##   tick. Nothing else: no wall clock, no scene-tree lookups, no input.
##   Outputs: one Control per row of the decoded HUD element table
##   (src/runtime/hud_plan.hpp JcHudElementId, 20 rows, table order), each
##   positioned from the decoded layout constants and carrying the element's
##   text slot / art. Public state APIs below feed the slots; the snapshot
##   drivers in game_root.gd call them once per fixed tick.
##   Errors: no path throws. Missing art becomes a labelled fallback texture
##   (meta "provenance" = "fallback"); missing fonts fall back to Godot's
##   default font; without content the layer still builds from the pure table.
##   Provenance: decoded rects are the hud_layout.hpp constants (mirrored here
##   because GDScript cannot link C++ constants; the C++ header stays the
##   source of truth). Native compositions are labelled "native" at their row.
##   Nothing is decoded that the W9.1 table does not name.
##   Determinism: every transition is tick-driven. The objective card
##   auto-hides after the decoded authored 3.0 s duration (ids 0x2e718dbe /
##   0x3ec76c8f, decoding-reference 6.6), counted in fixed ticks (120 Hz):
##   exactly OBJECTIVE_AUTO_HIDE_TICKS ticks after the objective text last
##   changed, the card hides (elapsed >= 360).
##   Headless-safe: plain Control/Label/TextureRect/ColorRect nodes, no
##   DisplayServer calls, no rendering assumptions; the fallback texture is a
##   plain ImageTexture (the dummy renderer accepts resource creation).

## The decoded HUD element order: JcHudElementId in hud_plan.hpp order.
const ELEMENT_NAMES: Array[String] = [
	"minimap",
	"minimap_background",
	"minimap_raster",
	"map_icon",
	"compass",
	"altimeter",
	"objective_panel",
	"combat_panel",
	"action_panel",
	"subtitle",
	"info_text",
	"relations",
	"safehouse_info",
	"equip_panel",
	"aim",
	"zone_text",
	"hit_indicator",
	"mission_banner",
	"flight_telemetry",
	"blackscreen",
]

## Text slot -> owning element (JcHudTextSlot rows of the hud_plan table).
const SLOT_ELEMENTS: Dictionary = {
	"objective": "objective_panel",
	"subtitle": "subtitle",
	"dialogue": "info_text",
	"prompt": "action_panel",
	"health": "combat_panel",
	"ammo": "combat_panel",
	"weapon": "combat_panel",
	"map_label": "minimap",
	"zone": "zone_text",
	"mission_notice": "mission_banner",
	"flight_telemetry": "flight_telemetry",
}

## Font family per text slot (hud_plan table: decoded where the row cites
## gui_pc.bl, native where the choice is an interpretation).
const SLOT_FONTS: Dictionary = {
	"objective": "font_hud_medium",
	"subtitle": "font_hud_medium",
	"dialogue": "font_hud_medium",
	"prompt": "font_hud_medium",
	"health": "font_hud_medium",
	"ammo": "font_hud_medium",
	"weapon": "font_hud_medium",
	"map_label": "font_pda_small",
	"zone": "font_hud_medium",
	"mission_notice": "font_hud_medium",
	"flight_telemetry": "",
}

## Primary art per element (the first art reference of the hud_plan row; the
## remaining references stay in the W9.1 plan report for later composition).
const ELEMENT_ART: Dictionary = {
	"minimap": "hud_minimap_frame.dds",
	"minimap_background": "hud_minimap_frame.dds",
	"minimap_raster": "hud_minimap_raster.dds",
	"map_icon": "pda_icon_player.dds",
	"compass": "hud_compass_n.dds",
	"altimeter": "hud_altitude_bg.dds",
	"combat_panel": "hud_health_background.dds",
	"subtitle": "pda_new_black_1.dds",
	"info_text": "frontend_dialogue_background.dds",
	"relations": "hud_relations_score.dds",
	"safehouse_info": "hud_handshake.dds",
	"equip_panel": "hud_equip_bg_new.dds",
	"aim": "aim_new_cross.dds",
	"hit_indicator": "hud_hit_indicator.dds",
}

## `decoded` panel rects at 640x360 (decoding-reference 6.6; mirrors
## src/runtime/hud_layout.cpp hud_panels_640x360()).
const PANELS_640X360: Dictionary = {
	"action": Rect2(360, 292, 272, 52),
	"subtitle": Rect2(368, 192, 240, 92),
	"combat": Rect2(16, 232, 336, 112),
	"objective": Rect2(16, 16, 404, 92),
}

## `decoded` panel rects at 1280x720 (decoding-reference 6.6; mirrors
## hud_panels_1280x720()). The project viewport is 1280x720, so this table is
## the one the shipped scene uses; other viewports scale it (native).
const PANELS_1280X720: Dictionary = {
	"action": Rect2(700, 618, 408, 78),
	"subtitle": Rect2(552, 498, 678, 108),
	"combat": Rect2(24, 528, 504, 168),
	"objective": Rect2(24, 24, 606, 138),
}

## `decoded` normalized minimap/altitude rects and compass glyph factors
## (hud_layout.hpp kCguiMiniMapNormRect, kCguiAltitudeMeterNormRect,
## kCompassDiscWFactor).
const MINIMAP_NORM := Rect2(0.874, 0.00995, 0.112, 0.16)
const ALTITUDE_NORM := Rect2(0.83297, 0.015, 0.014218, 0.116666)
const COMPASS_DISC_W_FACTOR := 0.222
## `decoded` player chevron width factor (hud_layout.hpp kPlayerChevronWFactor).
const PLAYER_CHEVRON_W_FACTOR := 0.20
## `decoded` compass arrow width factor (hud_layout.hpp kCompassArrowWFactor).
const COMPASS_ARROW_W_FACTOR := 0.14
## `decoded` altitude full scale (hud_layout.hpp kAltitudeFullScale).
const ALTITUDE_FULL_SCALE := 1000.0
## The fixed tick contract (game_root.gd FIXED_TICKS_PER_SECOND; W0.5).
const FIXED_TICKS_PER_SECOND := 120
## `decoded` authored objective auto-hide duration (3.0 s, hud_plan.hpp
## kObjectiveAutoHideSeconds) expressed in fixed ticks.
const OBJECTIVE_AUTO_HIDE_TICKS := 360

## Native anchors for elements with no decoded rect (rect_source none in the
## hud_plan table): a minimal composition only, never a claimed original rect.
const NATIVE_ANCHORS: Dictionary = {
	"aim": Control.PRESET_CENTER,
	"hit_indicator": Control.PRESET_CENTER,
	"mission_banner": Control.PRESET_CENTER,
	"zone_text": Control.PRESET_CENTER_TOP,
	"info_text": Control.PRESET_CENTER_BOTTOM,
	"relations": Control.PRESET_BOTTOM_LEFT,
	"safehouse_info": Control.PRESET_CENTER_LEFT,
	"equip_panel": Control.PRESET_CENTER_LEFT,
}
## `native`: the pre-W9 flight read-out position (game_root.gd W4.4 HUD).
const FLIGHT_HUD_POSITION := Vector2(24.0, 24.0)

## Authored HUD texture basename -> Texture2D (from game_root.hud_art()).
var art_textures: Dictionary = {}
## Font family -> Font (from game_root.hud_art()).
var fonts: Dictionary = {}

## Element name -> its Control root (20 entries once built).
var elements: Dictionary = {}
## Text slot -> its Label.
var labels: Dictionary = {}
## The command/status read-out (FMV, HUD subject, invulnerability).
var command_label: Label = null
## Layer-wide gate (W9.3 show_hud/hide_hud; hud_visible is authoritative).
var hud_visible: bool = true
## The last show_hud subject (action icon / message identifier; kept verbatim,
## no per-element mapping is decoded).
var hud_subject: String = ""
var built: bool = false

var _viewport_size := Vector2i(1280, 720)
var _decoded_elements: Dictionary = {}
var _objective_text: String = ""
var _objective_set_tick: int = -1
var _last_tick: int = 0
var _health_fraction: float = 1.0
var _altitude_fraction: float = 0.0
var _health_fill: ColorRect = null
var _altitude_fill: ColorRect = null
var _fade_rect: ColorRect = null
var _placeholder: Texture2D = null
## W9.4 minimap render tree: the clipped map root under the minimap element,
## its rotating map raster (the world-data bake when the bridge supplies one),
## the additive HUD gradient strip, the icon layer and the compass needle.
var _minimap_clip: Control = null
var _minimap_bake: TextureRect = null
var _minimap_raster: TextureRect = null
var _minimap_icon_layer: Control = null
var _minimap_icons: Array[TextureRect] = []
var _compass_needle: TextureRect = null


func _ready() -> void:
	mouse_filter = Control.MOUSE_FILTER_IGNORE
	set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	ensure_built()


## Creates the 20 element controls once (idempotent). Safe without art, fonts
## or a scene tree: every child is a plain Control.
func ensure_built() -> void:
	if built:
		return
	built = true
	for element_name: String in ELEMENT_NAMES:
		var element := Control.new()
		element.name = element_name
		element.mouse_filter = Control.MOUSE_FILTER_IGNORE
		add_child(element)
		elements[element_name] = element
		_build_element_content(element_name, element)


func _build_element_content(element_name: String, element: Control) -> void:
	match element_name:
		"minimap":
			_add_texture(element, "hud_minimap_frame.dds")
			_build_minimap_content(element)
			_add_label(element, "map_label", "MapLabel")
		"minimap_background":
			_add_texture(element, "hud_minimap_frame.dds")
		"minimap_raster":
			_add_texture(element, "hud_minimap_raster.dds")
		"map_icon":
			_add_texture(element, "pda_icon_player.dds")
		"compass":
			_add_texture(element, "hud_compass_n.dds")
			_compass_needle = _add_texture(element, "hud_compass_arrow.dds", "Needle")
		"altimeter":
			_add_texture(element, "hud_altitude_bg.dds")
			_altitude_fill = _add_fill(element, "AltitudeFill", Color(1, 1, 1, 0.85))
		"objective_panel":
			_add_label(element, "objective", "MissionHUD")
		"combat_panel":
			_add_texture(element, "hud_health_background.dds")
			_health_fill = _add_fill(element, "HealthFill", Color(0.85, 0.12, 0.12, 0.85))
			_add_label(element, "health", "HealthText")
			# W6.2: ammo and weapon read-outs. The slots are a native
			# composition inside the decoded combat panel (no authored ammo
			# layout is decoded).
			_add_label(element, "ammo", "AmmoText")
			_add_label(element, "weapon", "WeaponText")
		"action_panel":
			_add_label(element, "prompt", "PromptText")
			command_label = _new_label("CommandHUD", "font_hud_medium")
			element.add_child(command_label)
		"subtitle":
			_add_texture(element, "pda_new_black_1.dds")
			_add_label(element, "subtitle", "SubtitleText")
		"info_text":
			_add_texture(element, "frontend_dialogue_background.dds")
			_add_label(element, "dialogue", "DialogueText")
		"relations":
			_add_texture(element, "hud_relations_score.dds")
		"safehouse_info":
			_add_texture(element, "hud_handshake.dds")
		"equip_panel":
			_add_texture(element, "hud_equip_bg_new.dds")
		"aim":
			_add_texture(element, "aim_new_cross.dds")
		"zone_text":
			_add_label(element, "zone", "ZoneText")
		"hit_indicator":
			_add_texture(element, "hud_hit_indicator.dds")
		"mission_banner":
			_add_label(element, "mission_notice", "MissionBanner")
		"flight_telemetry":
			_add_label(element, "flight_telemetry", "FlightHUD")
		"blackscreen":
			_fade_rect = ColorRect.new()
			_fade_rect.name = "Fade"
			_fade_rect.mouse_filter = Control.MOUSE_FILTER_IGNORE
			_fade_rect.color = Color(0.0, 0.0, 0.0, 0.0)
			_fade_rect.visible = false
			_fade_rect.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
			element.add_child(_fade_rect)


## W9.4 minimap subtree under the decoded minimap element: the clipped map
## root (ocean base, rotating raster strip, icon layer). The player arrow is
## the existing `map_icon` element, driven by apply_minimap.
func _build_minimap_content(element: Control) -> void:
	_minimap_clip = Control.new()
	_minimap_clip.name = "MapClip"
	_minimap_clip.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_minimap_clip.clip_contents = true
	_minimap_clip.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	element.add_child(_minimap_clip)

	# `decoded` ocean fallback colour (107,130,99, decoding-reference 6.2).
	var ocean := ColorRect.new()
	ocean.name = "Ocean"
	ocean.mouse_filter = Control.MOUSE_FILTER_IGNORE
	ocean.color = Color(107.0 / 255.0, 130.0 / 255.0, 99.0 / 255.0, 1.0)
	ocean.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	_minimap_clip.add_child(ocean)

	# World-data bake raster (C5): the rotating map under the gradient strip.
	# Empty until the bridge supplies a bake; the capture fills it.
	_minimap_bake = TextureRect.new()
	_minimap_bake.name = "Bake"
	_minimap_bake.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_minimap_bake.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
	_minimap_bake.stretch_mode = TextureRect.STRETCH_SCALE
	_minimap_bake.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	_minimap_clip.add_child(_minimap_bake)

	_minimap_raster = _add_texture(_minimap_clip, "hud_minimap_raster.dds", "Raster")
	# The 8x64 gradient strip is additive over the map (decoding-reference
	# 6.4: blended additively at 1.0), never an opaque cover.
	var additive := CanvasItemMaterial.new()
	additive.blend_mode = CanvasItemMaterial.BLEND_MODE_ADD
	_minimap_raster.material = additive

	_minimap_icon_layer = Control.new()
	_minimap_icon_layer.name = "IconLayer"
	_minimap_icon_layer.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_minimap_icon_layer.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	_minimap_clip.add_child(_minimap_icon_layer)


func _add_texture(element: Control, art_name: String, node_name: String = "Art") -> TextureRect:
	var rect := TextureRect.new()
	rect.name = node_name
	rect.mouse_filter = Control.MOUSE_FILTER_IGNORE
	rect.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
	rect.stretch_mode = TextureRect.STRETCH_SCALE
	rect.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	rect.texture = art_textures.get(art_name, null) as Texture2D
	if rect.texture == null:
		rect.texture = _placeholder_texture()
		rect.set_meta("provenance", "fallback")
		rect.set_meta("art", art_name)
	else:
		rect.set_meta("provenance", "decoded")
		rect.set_meta("art", art_name)
	element.add_child(rect)
	return rect


func _add_fill(element: Control, fill_name: String, colour: Color) -> ColorRect:
	var fill := ColorRect.new()
	fill.name = fill_name
	fill.mouse_filter = Control.MOUSE_FILTER_IGNORE
	fill.color = colour
	element.add_child(fill)
	return fill


func _add_label(element: Control, slot: String, label_name: String) -> Label:
	var label := _new_label(label_name, str(SLOT_FONTS.get(slot, "")))
	if slot == "objective" or slot == "subtitle":
		label.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	element.add_child(label)
	labels[slot] = label
	return label


func _new_label(label_name: String, font_family: String) -> Label:
	var label := Label.new()
	label.name = label_name
	label.mouse_filter = Control.MOUSE_FILTER_IGNORE
	if not font_family.is_empty():
		var font := fonts.get(font_family, null) as Font
		if font != null:
			label.add_theme_font_override("font", font)
	return label


## Deterministic labelled placeholder for missing art (never original art).
func _placeholder_texture() -> Texture2D:
	if _placeholder != null:
		return _placeholder
	var image := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.35, 0.35, 0.35, 0.5))
	_placeholder = ImageTexture.create_from_image(image)
	_placeholder.set_meta("provenance", "fallback")
	return _placeholder


# --- layout ---------------------------------------------------------------------


func _norm_rect(rect: Rect2, viewport: Vector2) -> Rect2:
	return Rect2(
		roundi(rect.position.x * viewport.x),
		roundi(rect.position.y * viewport.y),
		roundi(rect.size.x * viewport.x),
		roundi(rect.size.y * viewport.y))


func _scaled_rect(rect: Rect2, scale: Vector2) -> Rect2:
	return Rect2(
		roundi(rect.position.x * scale.x),
		roundi(rect.position.y * scale.y),
		roundi(rect.size.x * scale.x),
		roundi(rect.size.y * scale.y))


## Positions every element. 640x360 uses the decoded low-resolution panel
## table verbatim; every other viewport scales the decoded 1280x720 table by
## viewport/1280x720 (native: no other decoded composition exists). The
## minimap/altitude rects are normalized and transform exactly. Native rows
## get a minimal anchor only.
func apply_layout(viewport_size: Vector2i) -> void:
	ensure_built()
	if viewport_size.x > 0 and viewport_size.y > 0:
		_viewport_size = viewport_size
	var viewport := Vector2(_viewport_size)
	if not is_inside_tree():
		size = viewport
	_decoded_elements = {}

	var panels: Dictionary = PANELS_1280X720
	var scale := Vector2.ONE
	if _viewport_size == Vector2i(640, 360):
		panels = PANELS_640X360
	else:
		scale = viewport / Vector2(1280.0, 720.0)

	_place("action_panel", _scaled_rect(panels["action"], scale))
	_place("subtitle", _scaled_rect(panels["subtitle"], scale))
	_place("combat_panel", _scaled_rect(panels["combat"], scale))
	_place("objective_panel", _scaled_rect(panels["objective"], scale))

	var minimap_rect := _norm_rect(MINIMAP_NORM, viewport)
	_place("minimap", minimap_rect)
	# `native`: the frame/raster/icon children are anchored to the decoded
	# minimap rect (their own complete rects are undecoded; hud_plan rows say
	# so). The compass disc is inscribed at the minimap's bottom-right corner
	# with the decoded 0.222*rect_w diameter (compass_geometry).
	_place("minimap_background", minimap_rect)
	_place("minimap_raster", minimap_rect)
	_place("map_icon", minimap_rect)
	var compass_size := roundi(COMPASS_DISC_W_FACTOR * minimap_rect.size.x)
	# The map square is rect-wide (72 px); the decoded rect is 72x77, so the
	# compass sits at the square's bottom-right corner, not the rect's.
	_place("compass", Rect2(
		minimap_rect.position +
			Vector2(minimap_rect.size.x - compass_size, minimap_rect.size.x - compass_size),
		Vector2(compass_size, compass_size)))
	_place("altimeter", _norm_rect(ALTITUDE_NORM, viewport))
	# `decoded`: sequence fades are full-screen black overlays.
	_place("blackscreen", Rect2(Vector2.ZERO, viewport))

	for element_name: String in NATIVE_ANCHORS:
		var element := elements[element_name] as Control
		element.set_anchors_and_offsets_preset(NATIVE_ANCHORS[element_name])
	elements["flight_telemetry"].set_anchors_and_offsets_preset(Control.PRESET_TOP_LEFT)
	elements["flight_telemetry"].position = FLIGHT_HUD_POSITION

	for slot: String in labels:
		_layout_label(slot)
	_layout_command_label()
	_update_health_fill()
	_update_altitude_fill()


func _place(element_name: String, rect: Rect2) -> void:
	var element := elements[element_name] as Control
	element.position = rect.position
	element.size = rect.size
	_decoded_elements[element_name] = true


func _layout_label(slot: String) -> void:
	var label := labels.get(slot) as Label
	if label == null:
		return
	var element_name := str(SLOT_ELEMENTS.get(slot, ""))
	if element_name == "combat_panel" and _decoded_elements.has(element_name):
		_layout_combat_label(slot, label)
		return
	if _decoded_elements.has(element_name):
		label.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT)
	else:
		label.set_anchors_and_offsets_preset(Control.PRESET_TOP_LEFT)
		label.size = label.get_combined_minimum_size()


func _layout_command_label() -> void:
	if command_label == null:
		return
	command_label.set_anchors_and_offsets_preset(Control.PRESET_TOP_LEFT)
	command_label.size = command_label.get_combined_minimum_size()
	var prompt := labels.get("prompt") as Label
	if prompt != null:
		command_label.position = Vector2(0.0, prompt.size.y)


## Native composition of the combat panel's text slots inside the decoded
## panel rect (no authored ammo/health layout is decoded): health top-left,
## ammo under it, weapon name at the bottom. Sizes are the labels' minimum.
func _layout_combat_label(slot: String, label: Label) -> void:
	var offsets := {
		"health": Vector2(8.0, 4.0),
		"ammo": Vector2(8.0, 40.0),
		"weapon": Vector2(8.0, 76.0),
	}
	label.set_anchors_and_offsets_preset(Control.PRESET_TOP_LEFT)
	label.position = offsets.get(slot, Vector2.ZERO)
	label.size = label.get_combined_minimum_size()


func _update_health_fill() -> void:
	if _health_fill == null:
		return
	var panel := elements["combat_panel"] as Control
	_health_fill.position = Vector2.ZERO
	_health_fill.size = Vector2(panel.size.x * _health_fraction, panel.size.y)


func _update_altitude_fill() -> void:
	if _altitude_fill == null:
		return
	var panel := elements["altimeter"] as Control
	var height := panel.size.y * _altitude_fraction
	_altitude_fill.position = Vector2(0.0, panel.size.y - height)
	_altitude_fill.size = Vector2(panel.size.x, height)


# --- state APIs -------------------------------------------------------------------


## Sets one text slot ("objective", "subtitle", "dialogue", "prompt", "health",
## "map_label", "zone", "mission_notice", "flight_telemetry"). Empty text
## keeps the label hidden.
func set_text(slot: String, text: String) -> void:
	ensure_built()
	var label := labels.get(slot) as Label
	if label == null:
		return
	label.text = text
	label.visible = not text.is_empty()
	_layout_label(slot)


func text_for(slot: String) -> String:
	var label := labels.get(slot) as Label
	return label.text if label != null else ""


func set_element_visible(element_name: String, value: bool) -> void:
	ensure_built()
	var element := elements.get(element_name) as Control
	if element != null:
		element.visible = value


## Health bar value in [0, 1] (native fill geometry inside the decoded combat
## panel; the clamp is the consumer policy).
func set_health(fraction: float, text: String = "") -> void:
	ensure_built()
	_health_fraction = clampf(fraction, 0.0, 1.0)
	if not text.is_empty():
		set_text("health", text)
	_update_health_fill()


## W6.2 combat read-out: health fraction + "HP n [AR n]" text, ammo
## ("n / magazine", "RELOAD" or "-"), weapon name (or DEAD), and the aim
## reticle visibility. Every value comes from the snapshot combat block; the
## layout inside the decoded panel is the native composition above.
func apply_combat(combat: Dictionary) -> void:
	ensure_built()
	var health := float(combat.get("health", 100.0))
	var max_health := float(combat.get("max_health", 100.0))
	var armour := float(combat.get("armour", 0.0))
	var fraction := 0.0 if max_health <= 0.0 else clampf(health / max_health, 0.0, 1.0)
	var health_text := "HP %d" % int(round(health))
	if armour > 0.0:
		health_text += "  AR %d" % int(round(armour))
	set_health(fraction, health_text)
	var ammo := int(combat.get("ammo", 0))
	var magazine := int(combat.get("magazine", 0))
	if bool(combat.get("reloading", false)):
		set_text("ammo", "RELOAD")
	elif magazine > 0:
		set_text("ammo", "%d / %d" % [ammo, magazine])
	else:
		set_text("ammo", "-")
	var weapon_name := str(combat.get("weapon_name", ""))
	if bool(combat.get("dead", false)):
		weapon_name = "DEAD"
	set_text("weapon", weapon_name)
	var aim := elements.get("aim") as Control
	if aim != null:
		aim.visible = hud_visible and bool(combat.get("aiming", false))


## Altitude meter value: AGL meters over the decoded full scale (1000 m); the
## white fill rises with the fraction (hud_layout altitude_state formula).
func set_altitude(agl: float, full_scale: float = ALTITUDE_FULL_SCALE) -> void:
	ensure_built()
	_altitude_fraction = 0.0 if full_scale <= 0.0 else clampf(agl / full_scale, 0.0, 1.0)
	_update_altitude_fill()


## Full-screen sequence fade: black overlay alpha in [0, 1], hidden when
## inactive (the decoded composition is a full-screen black overlay).
func set_fade(alpha: float, active: bool) -> void:
	ensure_built()
	if _fade_rect == null:
		return
	_fade_rect.visible = active
	if active:
		_fade_rect.color = Color(0.0, 0.0, 0.0, clampf(alpha, 0.0, 1.0))


func fade_rect() -> ColorRect:
	return _fade_rect


# --- W9.4 minimap -----------------------------------------------------------------


## Applies one minimap frame Dictionary (the `frame` block of
## game_bridge.minimap_state()): the map raster rotation, the draw-ordered icon
## sprites at their projected pixel rects, the centred player arrow and the
## compass north needle. Every icon is a plain TextureRect under the clipped
## IconLayer; missing art becomes a labelled placeholder (never null).
## Deterministic: the frame is the only input; no wall clock, no input.
func apply_minimap(frame: Dictionary) -> void:
	ensure_built()
	if frame.is_empty():
		return
	var rect: Dictionary = frame.get("minimap", {})
	var map_position := Vector2(float(rect.get("x", 0.0)), float(rect.get("y", 0.0)))
	var map_size := Vector2(float(rect.get("w", 0.0)), float(rect.get("h", 0.0)))
	# The map raster rotates with the heading (heading-up); the HUD gradient
	# strip stays in screen space (the oracle's bright band is horizontal even
	# at this frame's 87-degree heading).
	if _minimap_bake != null:
		_minimap_bake.rotation = float(frame.get("rotation_rad", 0.0))
		_minimap_bake.pivot_offset = _minimap_bake.size * 0.5
	if _minimap_raster != null:
		# The strip is a screen-space gradient over the square map.
		_minimap_raster.rotation = 0.0
		_minimap_raster.position = Vector2.ZERO
		_minimap_raster.size = Vector2(map_size.x, map_size.x)
	_sync_minimap_icons(frame.get("icons", []), map_position)
	_apply_player_arrow(frame, map_position, map_size)
	_apply_compass_needle(frame, map_size)


## Creates/reuses one TextureRect per placed icon, in draw order (the bridge
## already sorted by draw rank; child order is the draw order).
func _sync_minimap_icons(rows: Array, map_position: Vector2) -> void:
	if _minimap_icon_layer == null:
		return
	while _minimap_icons.size() < rows.size():
		var icon := TextureRect.new()
		icon.mouse_filter = Control.MOUSE_FILTER_IGNORE
		icon.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
		icon.stretch_mode = TextureRect.STRETCH_SCALE
		_minimap_icon_layer.add_child(icon)
		_minimap_icons.append(icon)
	for i: int in rows.size():
		var row: Dictionary = rows[i]
		var icon: TextureRect = _minimap_icons[i]
		var texture_name := _art_basename(String(row.get("texture", "")))
		var texture: Texture2D = art_textures.get(texture_name, null) as Texture2D
		icon.name = "Icon%d" % i
		icon.texture = texture if texture != null else _placeholder_texture()
		icon.set_meta("provenance", "decoded" if texture != null else "fallback")
		icon.set_meta("art", texture_name)
		icon.set_meta("category", String(row.get("category", "")))
		var icon_rect: Dictionary = row.get("rect", {})
		icon.position = Vector2(
			float(icon_rect.get("x", 0.0)), float(icon_rect.get("y", 0.0))) - map_position
		icon.size = Vector2(
			float(icon_rect.get("w", 0.0)), float(icon_rect.get("h", 0.0)))
		_minimap_icon_layer.move_child(icon, i)
	for i: int in range(rows.size(), _minimap_icons.size()):
		var extra := _minimap_icons[i]
		if is_instance_valid(extra):
			extra.free()
	_minimap_icons.resize(rows.size())


## The player arrow is the decoded `map_icon` element: centred on the minimap,
## `decoded` 0.20*rect_w chevron size, rotated by the native arrow convention.
func _apply_player_arrow(frame: Dictionary, map_position: Vector2, map_size: Vector2) -> void:
	var arrow := elements.get("map_icon") as Control
	if arrow == null:
		return
	var size_px := maxi(roundi(PLAYER_CHEVRON_W_FACTOR * map_size.x), 4)
	arrow.size = Vector2(size_px, size_px)
	# The map is a square of side rect_w; centre on it, not on the 72x77 rect.
	arrow.position = map_position + Vector2(map_size.x, map_size.x) * 0.5 - arrow.size * 0.5
	arrow.pivot_offset = arrow.size * 0.5
	arrow.rotation = float(frame.get("player_arrow_rotation_rad", 0.0))
	arrow.visible = hud_visible


## The decoded north vector rides the compass element as a 0.14*rect_w needle.
func _apply_compass_needle(frame: Dictionary, map_size: Vector2) -> void:
	if _compass_needle == null:
		return
	var north: Array = frame.get("north", [])
	var sx := float(north[0]) if north.size() > 0 else 0.0
	var sy := float(north[1]) if north.size() > 1 else 1.0
	var size_px := maxi(roundi(COMPASS_ARROW_W_FACTOR * map_size.x), 3)
	var compass := elements.get("compass") as Control
	_compass_needle.size = Vector2(size_px, size_px)
	_compass_needle.position = (compass.size - _compass_needle.size) * 0.5 if compass != null \
		else Vector2.ZERO
	_compass_needle.pivot_offset = _compass_needle.size * 0.5
	# `native` angle convention: the needle points at the north screen
	# direction; north is y-up (hud_layout), so the screen y is negated.
	_compass_needle.rotation = atan2(sx, sy)


## Authored path text -> lowercase basename (the art_textures key shape).
func _art_basename(path: String) -> String:
	return path.replace("\\", "/").get_file().to_lower()


## W9.3 show_hud/hide_hud: gates every HUD element (hud_visible is the
## authoritative snapshot flag; no per-element mapping of hud_subject is
## decoded). The full-screen fade is a screen effect, not HUD content (W5.4
## contract): the blackscreen element stays and only its fade rect is driven
## by set_fade.
func set_hud_visible(value: bool) -> void:
	ensure_built()
	hud_visible = value
	for element_name: String in elements:
		if element_name == "blackscreen":
			continue
		(elements[element_name] as Control).visible = value
	if value:
		_refresh_objective_visibility()
	if command_label != null:
		command_label.visible = value and not command_label.text.is_empty()


func show_hud() -> void:
	set_hud_visible(true)


func hide_hud() -> void:
	set_hud_visible(false)


## W9.3 command state: keeps the subject, renders the status read-out and
## applies hud_visible last.
func apply_command_state(command_state: Dictionary) -> void:
	ensure_built()
	hud_subject = str(command_state.get("hud_subject", ""))
	set_command_text(command_state)
	set_hud_visible(bool(command_state.get("hud_visible", true)))


## Renders the command-state lines (FMV label, HUD subject, status flags).
func set_command_text(command_state: Dictionary) -> void:
	ensure_built()
	if command_label == null:
		return
	var lines := PackedStringArray()
	var movie_subject: String = str(command_state.get("movie_subject", ""))
	if bool(command_state.get("movie_playing", false)):
		lines.append("FMV: %s" % movie_subject)
	elif int(command_state.get("movie_queue", 0)) > 0:
		lines.append("FMV queued: %d" % int(command_state.get("movie_queue", 0)))
	var subject: String = str(command_state.get("hud_subject", ""))
	if not subject.is_empty():
		lines.append("HUD: %s" % subject)
	if not bool(command_state.get("rico_vulnerable", true)):
		lines.append("INVULNERABLE")
	if not bool(command_state.get("ai_sighted", true)):
		lines.append("AI BLIND")
	command_label.text = "\n".join(lines)
	command_label.visible = not lines.is_empty() and hud_visible
	_layout_command_label()


## W9.3 flight telemetry: the W4.4 read-out line (phase, AGL altitude, speed)
## plus the deploy prompt. Presentation only.
func apply_flight(flight: Dictionary) -> void:
	if not bool(flight.get("active", false)):
		set_text("flight_telemetry", "")
		return
	var text := "%s  ALT %d M  SPD %d M/S" % [
		str(flight.get("phase_name", "ground")).to_upper(),
		int(float(flight.get("altitude_agl", 0.0))),
		int(float(flight.get("speed", 0.0))),
	]
	if bool(flight.get("deploy_prompt", false)):
		text += "\nDEPLOY PARACHUTE [E]"
	set_text("flight_telemetry", text)


## W9.3 mission HUD: objective text + counter progress (or the outcome line),
## the mission banner and the tick-driven objective auto-hide. `tick` is the
## deterministic integer tick; the timer resets whenever the rendered text
## changes and hides at exactly OBJECTIVE_AUTO_HIDE_TICKS elapsed ticks.
func apply_mission(mission: Dictionary, tick: int) -> void:
	ensure_built()
	if mission.is_empty():
		return
	var text: String = ""
	if bool(mission.get("complete", false)):
		text = "MISSION COMPLETE"
	elif str(mission.get("outcome_name", "")) == "failed":
		text = "MISSION FAILED: %s" % str(mission.get("failure_reason", ""))
	else:
		text = str(mission.get("objective_text", ""))
		for counter: Variant in mission.get("counters", []):
			if counter is Dictionary:
				var target: int = int(counter.get("target", -1))
				if target >= 0:
					text += "\n%s %d/%d" % [str(counter.get("name", "")),
						int(counter.get("count", 0)), target]
	if text != _objective_text:
		_objective_text = text
		_objective_set_tick = tick
	set_text("objective", text)

	var notice: String = ""
	if bool(mission.get("complete", false)):
		notice = "MISSION COMPLETE"
	elif str(mission.get("outcome_name", "")) == "failed":
		notice = "MISSION FAILED"
	set_text("mission_notice", notice)

	var panel := elements["objective_panel"] as Control
	_last_tick = tick
	if text.is_empty():
		panel.visible = false
		return
	panel.visible = hud_visible and _objective_elapsed() < OBJECTIVE_AUTO_HIDE_TICKS


## Elapsed fixed ticks since the objective text last changed (0 before any).
func _objective_elapsed() -> int:
	return _last_tick - _objective_set_tick if _objective_set_tick >= 0 else 0


## Re-applies the objective card state after show_hud (the auto-hide timer is
## independent of the layer gate).
func _refresh_objective_visibility() -> void:
	var panel := elements.get("objective_panel") as Control
	if panel == null:
		return
	if _objective_text.is_empty():
		panel.visible = false
		return
	panel.visible = _objective_elapsed() < OBJECTIVE_AUTO_HIDE_TICKS
