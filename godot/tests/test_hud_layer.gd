extends "res://tests/test_case.gd"

const JCHudLayer = preload("res://scripts/hud_layer.gd")
const JCGameRoot = preload("res://scripts/game_root.gd")

## Tests for the W9.2 HUD nodes and W9.3 HUD state (godot/scripts/hud_layer.gd):
## the 20 element controls of the decoded table, the decoded layout rects, the
## text slots from synthetic snapshot blocks, show_hud/hide_hud gating, the
## tick-driven objective auto-hide at the exactly 3.0 s boundary, flight
## telemetry, the full-screen fade and the no-art placeholder path.
##
## Pure GDScript: no extension, no installation and no wall clock are needed,
## so every test runs in a bare CI checkout (run_tests.gd contract).


func _hud() -> JCHudLayer:
	var hud := JCHudLayer.new()
	hud.ensure_built()
	hud.apply_layout(Vector2i(1280, 720))
	return hud


func _art_texture() -> ImageTexture:
	var image := Image.create(2, 2, false, Image.FORMAT_RGBA8)
	image.fill(Color(1, 0, 1, 1))
	return ImageTexture.create_from_image(image)


## --- W9.2 nodes -------------------------------------------------------------------


func test_element_controls_exist_by_name() -> void:
	var hud := _hud()
	expect_eq(hud.elements.size(), 20, "one control per decoded element row")
	var seen := {}
	for element_name: String in JCHudLayer.ELEMENT_NAMES:
		var element := hud.get_node_or_null(NodePath(element_name)) as Control
		expect_true(element != null, "element %s exists by name" % element_name)
		expect_false(seen.has(element_name), "element name %s is unique" % element_name)
		seen[element_name] = true
	expect_eq(JCHudLayer.ELEMENT_NAMES.size(), 20, "the element id table has 20 rows")
	# Table order = enum order: the full-screen fade is composed last (on top).
	expect_eq(hud.elements["blackscreen"].get_index(), 19, "blackscreen is the last child")
	hud.free()


func test_decoded_layout_rects() -> void:
	var hud := _hud()
	expect_eq(hud.elements["objective_panel"].position, Vector2(24, 24), "objective x/y")
	expect_eq(hud.elements["objective_panel"].size, Vector2(606, 138), "objective w/h")
	expect_eq(hud.elements["action_panel"].position, Vector2(700, 618), "action x/y")
	expect_eq(hud.elements["action_panel"].size, Vector2(408, 78), "action w/h")
	expect_eq(hud.elements["subtitle"].position, Vector2(552, 498), "subtitle x/y")
	expect_eq(hud.elements["combat_panel"].size, Vector2(504, 168), "combat w/h")
	# The 640x360 decoded table is used verbatim at that resolution.
	hud.apply_layout(Vector2i(640, 360))
	expect_eq(hud.elements["action_panel"].position, Vector2(360, 292), "low-res action x/y")
	expect_eq(hud.elements["objective_panel"].size, Vector2(404, 92), "low-res objective w/h")
	# The normalized minimap/altitude rects transform to the decoded pixels.
	hud.apply_layout(Vector2i(640, 480))
	expect_eq(hud.elements["minimap"].position, Vector2(559, 5), "minimap x/y at 640x480")
	expect_eq(hud.elements["minimap"].size, Vector2(72, 77), "minimap w/h at 640x480")
	expect_eq(hud.elements["altimeter"].position, Vector2(533, 7), "altimeter x/y")
	expect_eq(hud.elements["altimeter"].size, Vector2(9, 56), "altimeter w/h")
	# Compass disc = 0.222 * minimap width, inscribed at the map square's
	# bottom-right (the square is rect-wide; the 72x77 rect is taller).
	expect_eq(hud.elements["compass"].size, Vector2(16, 16), "compass disc diameter")
	expect_eq(hud.elements["compass"].position, Vector2(615, 61), "compass inscribed at the square corner")
	hud.free()


func test_placeholder_path_without_art() -> void:
	var hud := _hud()  # no art resources handed in
	var minimap_art := hud.elements["minimap"].get_node_or_null("Art") as TextureRect
	expect_true(minimap_art != null, "art child exists")
	if minimap_art != null:
		expect_true(minimap_art.texture != null, "missing art becomes a placeholder, never null")
		expect_eq(String(minimap_art.get_meta("provenance", "")), "fallback",
				"the placeholder is labelled fallback, never original art")
		expect_eq(String(minimap_art.get_meta("art", "")), "hud_minimap_frame.dds",
				"the placeholder names the missing art")
	hud.free()


func test_art_texture_is_used_when_present() -> void:
	var hud := JCHudLayer.new()
	var texture := _art_texture()
	hud.art_textures = {"hud_minimap_frame.dds": texture}
	hud.ensure_built()
	var minimap_art := hud.elements["minimap"].get_node_or_null("Art") as TextureRect
	expect_true(minimap_art != null, "art child exists")
	if minimap_art != null:
		expect_true(minimap_art.texture == texture, "the decoded texture is used verbatim")
		expect_eq(String(minimap_art.get_meta("provenance", "")), "decoded",
				"present art is labelled decoded")
	hud.free()


## --- W9.3 state -------------------------------------------------------------------


func test_text_slots_from_synthetic_snapshot() -> void:
	var hud := _hud()
	hud.apply_mission({
		"objective_text": "Meet with Sheldon",
		"complete": false,
		"outcome_name": "playing",
		"counters": [{"name": "Assault_2", "count": 3, "target": 7}],
	}, 0)
	expect_eq(hud.text_for("objective"), "Meet with Sheldon\nAssault_2 3/7",
			"objective text plus counter progress")
	hud.set_text("subtitle", "Radio line")
	hud.set_text("dialogue", "Dialogue line")
	hud.set_text("prompt", "Press E")
	hud.set_text("health", "100")
	hud.set_text("map_label", "PDA")
	hud.set_text("zone", "Desert")
	expect_eq(hud.text_for("subtitle"), "Radio line", "subtitle slot")
	expect_eq(hud.text_for("dialogue"), "Dialogue line", "dialogue slot")
	expect_eq(hud.text_for("prompt"), "Press E", "prompt slot")
	expect_eq(hud.text_for("health"), "100", "health slot")
	expect_eq(hud.text_for("map_label"), "PDA", "map label slot")
	expect_eq(hud.text_for("zone"), "Desert", "zone slot")
	hud.apply_mission({"complete": true, "outcome_name": "complete"}, 0)
	expect_eq(hud.text_for("objective"), "MISSION COMPLETE", "complete outcome line")
	expect_eq(hud.text_for("mission_notice"), "MISSION COMPLETE", "mission banner")
	hud.apply_mission({"complete": false, "outcome_name": "failed",
			"failure_reason": "gameover"}, 0)
	expect_true(hud.text_for("objective").begins_with("MISSION FAILED"),
			"failed outcome line keeps the reason")
	expect_eq(hud.text_for("mission_notice"), "MISSION FAILED", "failed banner")
	hud.free()


func test_show_hide_hud_gating() -> void:
	var hud := _hud()
	hud.set_text("prompt", "Press E")
	hud.set_fade(0.4, true)
	hud.apply_command_state({"hud_visible": false, "hud_subject": "weapon_icon"})
	expect_false(hud.hud_visible, "hide_hud clears the layer gate")
	expect_false(hud.elements["action_panel"].visible, "a HUD element is hidden")
	expect_false(hud.command_label.visible, "the hidden layer hides the command read-out")
	expect_true(hud.elements["blackscreen"].visible, "the fade is a screen effect, not HUD content")
	expect_true(hud.fade_rect().visible, "the active fade survives hide_hud")
	expect_eq(hud.hud_subject, "weapon_icon", "the subject is kept verbatim")
	hud.apply_command_state({"hud_visible": true, "movie_playing": true,
			"movie_subject": "M01Intro"})
	expect_true(hud.hud_visible, "show_hud re-enables the layer")
	expect_true(hud.elements["action_panel"].visible, "a HUD element is shown again")
	expect_true(hud.command_label.visible, "command read-out visible while HUD is on")
	expect_true(hud.command_label.text.contains("FMV: M01Intro"), "FMV line rendered")
	hud.apply_command_state({"hud_visible": true, "movie_queue": 2,
			"rico_vulnerable": false, "ai_sighted": false})
	expect_true(hud.command_label.text.contains("FMV queued: 2"), "queue line")
	expect_true(hud.command_label.text.contains("INVULNERABLE"), "status marker")
	expect_true(hud.command_label.text.contains("AI BLIND"), "blind marker")
	hud.free()


func test_objective_auto_hide_at_exact_boundary() -> void:
	var hud := _hud()
	expect_eq(JCHudLayer.OBJECTIVE_AUTO_HIDE_TICKS,
			int(round(3.0 * 120.0)), "3.0 s at 120 Hz is 360 ticks")
	var panel := hud.elements["objective_panel"] as Control
	hud.apply_mission({"objective_text": "A"}, 10)
	expect_true(panel.visible, "the card shows when the objective arrives")
	hud.apply_mission({"objective_text": "A"}, 369)  # 359 ticks elapsed
	expect_true(panel.visible, "still visible one tick before 3.0 s")
	hud.apply_mission({"objective_text": "A"}, 370)  # exactly 360 ticks
	expect_false(panel.visible, "hidden exactly at 3.0 s")
	hud.apply_mission({"objective_text": "B"}, 371)
	expect_true(panel.visible, "a new objective re-shows the card and resets the timer")
	hud.apply_mission({"objective_text": "B"}, 731)  # 360 ticks after the reset
	expect_false(panel.visible, "the reset timer hides at the boundary again")
	hud.free()


func test_flight_telemetry_slot() -> void:
	var hud := _hud()
	hud.apply_flight({"active": true, "phase_name": "gliding", "altitude_agl": 123.4,
			"speed": 11.2, "deploy_prompt": false})
	expect_eq(hud.text_for("flight_telemetry"), "GLIDING  ALT 123 M  SPD 11 M/S",
			"the gliding read-out")
	hud.apply_flight({"active": true, "phase_name": "freefall", "altitude_agl": 800.0,
			"speed": 45.0, "deploy_prompt": true})
	expect_true(hud.text_for("flight_telemetry").contains("DEPLOY PARACHUTE [E]"),
			"the deploy prompt")
	hud.apply_flight({"active": false})
	expect_eq(hud.text_for("flight_telemetry"), "", "inactive flight clears the slot")
	hud.free()


func test_fade_and_meter_values() -> void:
	var hud := _hud()
	hud.set_fade(0.5, true)
	expect_true(hud.fade_rect().visible, "fade overlay visible while active")
	expect_true(absf(hud.fade_rect().color.a - 0.5) < 0.0001, "fade alpha follows the state")
	hud.set_fade(2.0, true)
	expect_true(absf(hud.fade_rect().color.a - 1.0) < 0.0001, "alpha clamps to [0, 1]")
	hud.set_fade(0.5, false)
	expect_false(hud.fade_rect().visible, "inactive fade hides the overlay")
	# Altitude: 500 m over the decoded 1000 m full scale fills half the meter
	# height from the bottom.
	var altimeter := hud.elements["altimeter"] as Control
	hud.set_altitude(500.0)
	var altitude_fill := altimeter.get_node("AltitudeFill") as ColorRect
	expect_true(absf(altitude_fill.size.y - altimeter.size.y * 0.5) < 0.001,
			"altitude fill is half height at 500/1000")
	expect_true(absf(altitude_fill.position.y - altimeter.size.y * 0.5) < 0.001,
			"the fill rises from the bottom")
	# Health: half of the decoded combat panel width.
	var combat := hud.elements["combat_panel"] as Control
	hud.set_health(0.5, "50")
	var health_fill := combat.get_node("HealthFill") as ColorRect
	expect_true(absf(health_fill.size.x - combat.size.x * 0.5) < 0.001,
			"health fill is half width")
	expect_eq(hud.text_for("health"), "50", "health text slot")
	hud.free()


## --- game_root wiring -------------------------------------------------------------


func test_game_root_drives_hud_layer_on_fixed_tick() -> void:
	var root := JCGameRoot.new()
	var canvas := CanvasLayer.new()
	root.add_child(canvas)
	root.hud_layer = canvas
	root.update_mission_hud({"objective_text": "A"})
	expect_true(root.hud_control != null, "the first HUD update builds the layer")
	if root.hud_control != null:
		expect_true(root.mission_hud == root.hud_control.labels.get("objective"),
				"the legacy mission_hud points into the HudLayer tree")
		expect_eq(root.mission_hud.get_parent().name, "objective_panel",
				"the objective label lives under its decoded element")
	# The driver passes the integer tick: 360 ticks after the text arrived the
	# card hides, no wall clock involved.
	root.tick = 360
	root.update_mission_hud({"objective_text": "A"})
	if root.hud_control != null:
		expect_false(root.hud_control.elements["objective_panel"].visible,
				"the fixed tick hides the objective card at 3.0 s")
	root.shutdown()
	root.free()
