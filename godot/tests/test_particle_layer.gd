extends "res://tests/test_case.gd"

## W2.7 particle layer frontend tests (docs/playability-plan.md W2.7):
##   - the plan -> template structure (one hidden billboard template per
##     behaviour, one decal template) built headlessly;
##   - materials use the jc_emissive / jc_decal shaders and set only DECLARED
##     uniforms (texture_diffuse+tint / texture_diffuse+light_color);
##   - atlas frames become AtlasTexture regions over the decoded grid;
##   - the native procedural fallback path when an effect record is missing;
##   - the event -> behaviour -> effect spawn mapping and the W8.3 water_fx
##     plan overlay (additive: every old key stays).
## Synthetic plans only - no install root, no corpus, no wall clock, no
## original assets.

const JCParticleLayer = preload("res://scripts/particle_layer.gd")
const JCWaterFx = preload("res://scripts/water_fx.gd")


func _atlas() -> Texture2D:
	var image := Image.create(8, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.5, 0.25, 0.75, 1.0))
	return ImageTexture.create_from_image(image)


func _provider(_kind: String, _name: String) -> Texture2D:
	return _atlas()


func _effect(name: String, behaviour: String, material: String = "emissive") -> Dictionary:
	return {
		"name": name,
		"display_name": name.get_slice(".", 0),
		"record": 7,
		"catalog_matched": true,
		"has_document": true,
		"behaviour": behaviour,
		"material": material,
		"atlas": {
			"texture": "textures\\particles\\water_ring.dds",
			"record_id": 2679611970,
			"width": 512, "height": 128,
			"columns": 4, "rows": 1, "frame_count": 4,
			"additive": false,
			"provenance": "decoded",
		},
		"size": 0.4,
		"lifetime": 2.22656,
		"has": {"document": true, "size": true, "lifetime": true,
			"force": false, "blend": true, "animation": false},
		"blend": {"additive": false, "provenance": "decoded"},
		"force_lateral_a": 0.0, "force_vertical": 0.0, "force_lateral_b": 0.0,
		"animation": {},
	}


func _fallback(behaviour: String) -> Dictionary:
	return {
		"behaviour": behaviour,
		"name": "procedural_%s" % behaviour,
		"additive": behaviour == "muzzle",
		"lifetime": 0.5,
		"gravity": -9.8,
		"drag": 2.0,
		"start_size": 0.2,
		"end_size": 0.05,
		"start_alpha": 0.8,
		"layers": ["flash", "smoke", "spark", "dust"],
		"provenance": "native",
		"note": "native",
	}


func _plan() -> Dictionary:
	var fallbacks: Array = []
	for behaviour: String in JCParticleLayer.BEHAVIOURS:
		fallbacks.append(_fallback(behaviour))
	return {
		"hash": 4242,
		"effects": [
			_effect("Muzzleflash.xml", "muzzle"),
			_effect("water_rings.xml", "water_ring"),
			_effect("decal_blood.xml", "generic", "decal"),
		],
		"sub_effects": [_effect("air_exp_fire", "explosion")],
		"decals": [{"name": "decal_blood.xml", "record": 7, "size": 0.35,
			"lifetime": 8.0, "fade": true, "alpha_blend": true,
			"provenance": "native"}],
		"fallbacks": fallbacks,
	}


func test_particle_layer_builds_templates_from_a_plan() -> void:
	begin_test("test_particle_layer_builds_templates_from_a_plan")
	var layer: Node3D = JCParticleLayer.new()
	var report: Dictionary = layer.build_from_plan(_plan(), Callable(self, "_provider"))
	expect_eq(int(report.get("effects", 0)), 4, "three catalog effects + one sub-effect")
	expect_eq(int(report.get("fallbacks", 0)), 7, "seven native fallbacks")
	expect_eq(int(report.get("decals", 0)), 1, "one decal row")
	expect_eq(int(report.get("hash", 0)), 4242, "plan hash carried")
	expect_true(int(report.get("templates", 0)) >= 4, "a template per used behaviour")
	expect_true(layer.template_nodes.has("muzzle"), "muzzle template")
	expect_true(layer.template_nodes.has("explosion"), "explosion template (sub-effect)")
	var muzzle: MeshInstance3D = layer.template_nodes["muzzle"]
	expect_false(muzzle.visible, "templates start hidden")
	expect_true(muzzle.mesh is QuadMesh, "billboard quad template")
	layer.clear()
	expect_eq(layer.get_child_count(), 0, "clear frees every template")
	layer.free()


func test_particle_layer_materials_use_declared_uniforms_only() -> void:
	begin_test("test_particle_layer_materials_use_declared_uniforms_only")
	var atlas := _atlas()
	var emissive: Dictionary = JCParticleLayer.make_material("emissive", atlas)
	expect_false(bool(emissive.get("fallback", true)), "emissive shader loads")
	var material = emissive.get("material")
	expect_true(material is ShaderMaterial, "emissive is a ShaderMaterial")
	if material is ShaderMaterial:
		expect_true(material.get_shader().resource_path.ends_with("jc_emissive.gdshader"),
			"emissive family uses jc_emissive")
		expect_eq(material.get_shader_parameter("texture_diffuse"), atlas,
			"texture_diffuse bound")
		expect_eq(material.get_shader_parameter("tint"), Color(1, 1, 1, 1),
			"tint keeps the native white default")
	var decal: Dictionary = JCParticleLayer.make_material("decal", atlas)
	var decal_material = decal.get("material")
	expect_true(decal_material is ShaderMaterial, "decal is a ShaderMaterial")
	if decal_material is ShaderMaterial:
		expect_true(decal_material.get_shader().resource_path.ends_with("jc_decal.gdshader"),
			"decal family uses jc_decal")
		expect_true(decal_material.get_shader_parameter("texture_diffuse") != null,
			"texture_diffuse bound")
		expect_eq(decal_material.get_shader_parameter("light_color"), Color(1, 1, 1, 1),
			"light_color keeps the native white default")
	var emissive_uniforms: Array[String] = JCParticleLayer.material_uniforms("emissive")
	expect_eq(emissive_uniforms.size(), 2, "two emissive declared uniforms")
	expect_eq(emissive_uniforms[0], "texture_diffuse", "emissive uniform 0")
	expect_eq(emissive_uniforms[1], "tint", "emissive uniform 1")
	var decal_uniforms: Array[String] = JCParticleLayer.material_uniforms("decal")
	expect_eq(decal_uniforms.size(), 2, "two decal declared uniforms")
	expect_eq(decal_uniforms[0], "texture_diffuse", "decal uniform 0")
	expect_eq(decal_uniforms[1], "light_color", "decal uniform 1")


func test_particle_layer_atlas_frames_and_fallbacks() -> void:
	begin_test("test_particle_layer_atlas_frames_and_fallbacks")
	var atlas := JCParticleLayer.atlas_texture(_atlas(), 4, 1, 1)
	expect_true(atlas is AtlasTexture, "multi-frame atlas becomes an AtlasTexture")
	if atlas is AtlasTexture:
		expect_eq(atlas.region, Rect2(2, 0, 2, 4), "frame 1 of a 4x1 grid over 8x4")
	expect_eq(JCParticleLayer.atlas_texture(_atlas(), 1, 1, 0) is AtlasTexture, false,
		"1x1 grid keeps the full texture")
	expect_eq(JCParticleLayer.atlas_texture(null, 4, 1, 0), null, "no texture, no atlas")

	# An event with no record in the plan falls back to native constants.
	var plan := _plan()
	plan["effects"] = []
	plan["sub_effects"] = []
	var config: Dictionary = JCParticleLayer.spawn_config(plan, "muzzle_flash")
	expect_eq(String(config.get("provenance", "")), "native_fallback",
		"missing record is labelled native")
	expect_eq(String(config.get("behaviour", "")), "muzzle", "behaviour still maps")
	expect_eq(float(config.get("lifetime", 0.0)), 0.5, "fallback lifetime")
	expect_eq(float(config.get("size", 0.0)), 0.2, "fallback start size")


func test_particle_layer_event_spawn_mapping() -> void:
	begin_test("test_particle_layer_event_spawn_mapping")
	expect_eq(JCParticleLayer.event_behaviour("muzzle_flash"), "muzzle", "muzzle event")
	expect_eq(JCParticleLayer.event_behaviour("water_bubble"), "bubble", "bubble event")
	expect_eq(JCParticleLayer.event_behaviour("unknown"), "", "unknown event")
	var plan := _plan()
	var muzzle: Dictionary = JCParticleLayer.effect_for(plan, "muzzle_flash")
	expect_eq(String(muzzle.get("name", "")), "Muzzleflash.xml", "first muzzle effect")
	var config: Dictionary = JCParticleLayer.spawn_config(plan, "muzzle_flash")
	expect_eq(String(config.get("provenance", "")), "decoded", "decoded record wins")
	expect_eq(int(config.get("columns", 0)), 4, "atlas columns carried")
	expect_eq(int(config.get("frame_count", 0)), 4, "frame count carried")
	# spawn_event is headless-safe: null outside the tree.
	var layer: Node3D = JCParticleLayer.new()
	expect_eq(layer.spawn_event("muzzle_flash", Vector3.ZERO), null,
		"no spawn outside the tree")
	layer.free()


func test_water_fx_plan_overlay_is_additive() -> void:
	begin_test("test_water_fx_plan_overlay_is_additive")
	expect_eq(JCWaterFx.plan_event_name(JCWaterFx.KIND_PLAYER_SWIM), "water_bubble",
		"swim prefers the bubble effect")
	expect_eq(JCWaterFx.plan_event_name(JCWaterFx.KIND_PROJECTILE_SPLASH), "water_ring",
		"splash prefers the ring effect")
	expect_eq(JCWaterFx.plan_event_name(99), "", "unknown kind has no plan event")
	var native: Dictionary = JCWaterFx.particle_config(
		JCWaterFx.KIND_PROJECTILE_SPLASH, 0.5, 1234)
	expect_eq(String(native.get("plan_provenance", "")), "native",
		"no plan row keeps the native curve")
	expect_eq(float(native.get("lifetime", 0.0)), JCWaterFx.RING_LIFETIME,
		"W8.3 ring lifetime unchanged")
	var effect := _effect("water_rings.xml", "water_ring")
	effect["lifetime"] = 3.5
	var overlaid: Dictionary = JCWaterFx.particle_config(
		JCWaterFx.KIND_PROJECTILE_SPLASH, 0.5, 1234, effect)
	expect_eq(String(overlaid.get("plan_provenance", "")), "decoded",
		"decoded document value applied")
	expect_eq(float(overlaid.get("lifetime", 0.0)), 3.5, "lifetime replaced")
	expect_eq(int(overlaid.get("atlas_columns", 0)), 4, "atlas columns exposed")
	expect_eq(int(overlaid.get("atlas_rows", 0)), 1, "atlas rows exposed")
	expect_eq(int(overlaid.get("atlas_record", 0)), 2679611970, "atlas record exposed")
	for key: String in ["kind", "kind_name", "atlas", "frame", "seed", "one_shot",
			"emitter", "amount", "explosiveness", "direction", "spread", "color",
			"additive", "gravity", "scale_min", "scale_max"]:
		expect_true(overlaid.has(key), "W8.3 key kept: %s" % key)


func test_particle_plan_report_requires_boot() -> void:
	begin_test("test_particle_plan_report_requires_boot")
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var bridge: Object = ClassDB.instantiate("JCGameBridge")
	expect_true(bridge != null and bridge.has_method("particle_plan_report"),
		"JCGameBridge exposes particle_plan_report")
	var result: Dictionary = bridge.particle_plan_report(false)
	expect_eq(String(result.get("disposition", "")), "error",
		"unbooted bridge answers the structured error")
	expect_false((result.get("error", {}) as Dictionary).is_empty(),
		"error dictionary carries the reason")
	expect_eq((result.get("effects", []) as Array).size(), 0, "no effects on the error path")
