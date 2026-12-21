extends Node3D

## W2.7 particle/effect presentation layer (docs/playability-plan.md W2.7).
##
## Consumes the particle plan Dictionary built by
## JCGameBridge.particle_plan_report() (the pure plan in
## src/extension/particle_plan.{hpp,cpp}) and presents it:
##   - one hidden billboard TEMPLATE per behaviour (MeshInstance3D + QuadMesh +
##     the jc_emissive ShaderMaterial) and one hidden decal template
##     (PlaneMesh + the jc_decal ShaderMaterial);
##   - spawn_event() turns one runtime event (muzzle/impact/explosion/water)
##     into a one-shot CPUParticles3D under this node, textured from the
##     decoded atlas identity when it resolves, or the native procedural
##     fallback when no record exists.
##
## Materials set only DECLARED uniforms: jc_emissive declares texture_diffuse
## and tint; jc_decal declares texture_diffuse and light_color. Atlas frames are
## AtlasTexture regions over the decoded frame grid.
##
## Headless-safe: templates are plain resources and spawn_event() returns null
## without a tree, a scene root or on the headless display server (like
## water_fx.gd). No wall clock, no global RNG: every native value comes from the
## plan's fallback table.

const EMISSIVE_SHADER: String = "res://shaders/jc_emissive.gdshader"
const DECAL_SHADER: String = "res://shaders/jc_decal.gdshader"
const MAX_LIVE_EMITTERS: int = 12

## Behaviour order mirrors just_godot::JcParticleBehaviour.
const BEHAVIOURS: Array[String] = [
	"muzzle", "shell", "impact", "explosion", "water_ring", "bubble", "generic",
]

## Event -> documented effect stem preference (native; mirrors the C++ plan).
const EVENT_PREFERRED: Dictionary = {
	"muzzle_flash": "muzzleflash",
	"shell_eject": "bullitshells",
	"bullet_impact": "bullet_hit",
	"explosion": "air_exp_fire",
	"water_ring": "water_rings",
	"water_bubble": "bubbles",
}

## Event -> behaviour mirrors the pure C++ mapping (native policy).
const EVENT_BEHAVIOURS: Dictionary = {
	"muzzle_flash": "muzzle",
	"shell_eject": "shell",
	"bullet_impact": "impact",
	"explosion": "explosion",
	"water_ring": "water_ring",
	"water_bubble": "bubble",
	"water_spray": "generic",
}

## One hidden template per built behaviour, keyed by behaviour name.
var template_nodes: Dictionary = {}
## Decal template (jc_decal material), null when the plan has no decal.
var decal_template: MeshInstance3D = null
## Indexed plan rows: behaviour -> Array[Dictionary] in plan order.
var effects_by_behaviour: Dictionary = {}
var fallbacks_by_behaviour: Dictionary = {}
var decal_rows: Array = []
## The plan the layer presents (kept so spawn_config can run without a rebuild).
var last_plan: Dictionary = {}
## The last build report (deterministic; no wall clock).
var last_report: Dictionary = {}

var _live: Array = []


## Frees every built template and live one-shot. Safe to call repeatedly.
func clear() -> void:
	for key: Variant in template_nodes.keys():
		var node: Node = template_nodes[key]
		if is_instance_valid(node):
			if node.get_parent() == self:
				remove_child(node)
			node.free()
	template_nodes.clear()
	if decal_template != null and is_instance_valid(decal_template):
		if decal_template.get_parent() == self:
			remove_child(decal_template)
		decal_template.free()
	decal_template = null
	for entry: Variant in _live:
		if entry is Node and is_instance_valid(entry):
			(entry as Node).queue_free()
	_live.clear()
	effects_by_behaviour.clear()
	fallbacks_by_behaviour.clear()
	decal_rows.clear()


## Builds the templates from one plan Dictionary.
##
## texture_provider is an optional Callable(kind: String, name: String) ->
## Texture2D used to resolve an atlas identity (kind "atlas", name the authored
## texture path). A miss keeps the diagnostic checker (labelled fallback, never
## original art).
## Returns the report Dictionary:
##   behaviours, templates, decals, effects, fallbacks, missing_textures,
##   material_fallbacks, hash.
func build_from_plan(plan: Dictionary, texture_provider: Callable = Callable()) -> Dictionary:
	clear()
	var report: Dictionary = {
		"behaviours": 0,
		"templates": 0,
		"decals": 0,
		"effects": 0,
		"fallbacks": 0,
		"missing_textures": 0,
		"material_fallbacks": 0,
		"hash": int(plan.get("hash", 0)),
	}
	for row: Variant in plan.get("effects", []) + plan.get("sub_effects", []):
		if not (row is Dictionary):
			continue
		var effect: Dictionary = row
		var behaviour := String(effect.get("behaviour", "generic"))
		if not effects_by_behaviour.has(behaviour):
			effects_by_behaviour[behaviour] = []
		effects_by_behaviour[behaviour].append(effect)
		report["effects"] = int(report["effects"]) + 1
	for row: Variant in plan.get("fallbacks", []):
		if not (row is Dictionary):
			continue
		var fallback: Dictionary = row
		fallbacks_by_behaviour[String(fallback.get("behaviour", "generic"))] = fallback
		report["fallbacks"] = int(report["fallbacks"]) + 1
	for row: Variant in plan.get("decals", []):
		if row is Dictionary:
			decal_rows.append(row)

	for behaviour: String in BEHAVIOURS:
		if not effects_by_behaviour.has(behaviour) and not fallbacks_by_behaviour.has(behaviour):
			continue
		var template := _build_template(behaviour, texture_provider)
		if template == null:
			continue
		template_nodes[behaviour] = template
		report["templates"] = int(report["templates"]) + 1
		if bool(template.get_meta("missing_texture", false)):
			report["missing_textures"] = int(report["missing_textures"]) + 1
		if bool(template.get_meta("material_fallback", false)):
			report["material_fallbacks"] = int(report["material_fallbacks"]) + 1
	report["behaviours"] = template_nodes.size()
	if not decal_rows.is_empty():
		decal_template = _build_decal_template(texture_provider)
		if decal_template != null:
			report["decals"] = decal_rows.size()
	last_plan = plan
	last_report = report
	return report


## One hidden billboard template for a behaviour: QuadMesh sized from the first
## effect (or fallback), ShaderMaterial with declared uniforms only.
func _build_template(behaviour: String, provider: Callable) -> MeshInstance3D:
	var effects: Array = effects_by_behaviour.get(behaviour, [])
	var effect: Dictionary = effects[0] if not effects.is_empty() else {}
	var fallback: Dictionary = fallbacks_by_behaviour.get(behaviour, {})
	var atlas: Dictionary = effect.get("atlas", {})
	var texture := _resolve_texture(provider, atlas)
	var material_result := make_material("emissive", texture)
	var quad := QuadMesh.new()
	quad.size = Vector2(_base_size(effect, fallback), _base_size(effect, fallback))
	quad.material = material_result["material"]
	var node := MeshInstance3D.new()
	node.name = "ParticleTemplate_%s" % behaviour
	node.mesh = quad
	node.visible = false
	node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	node.set_meta("missing_texture", texture == null)
	node.set_meta("material_fallback", bool(material_result["fallback"]))
	add_child(node)
	return node


## One hidden decal template: horizontal PlaneMesh with the jc_decal material.
func _build_decal_template(provider: Callable) -> MeshInstance3D:
	var row: Dictionary = decal_rows[0] if not decal_rows.is_empty() else {}
	var texture := _resolve_texture(provider, {})
	var material_result := make_material("decal", texture)
	var plane := PlaneMesh.new()
	plane.size = Vector2(float(row.get("size", 0.35)), float(row.get("size", 0.35)))
	plane.material = material_result["material"]
	var node := MeshInstance3D.new()
	node.name = "ParticleDecalTemplate"
	node.mesh = plane
	node.visible = false
	node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	node.set_meta("missing_texture", texture == null)
	node.set_meta("material_fallback", bool(material_result["fallback"]))
	add_child(node)
	return node


## Builds the ShaderMaterial for one family with declared uniforms only.
## Returns {material, fallback}: fallback is true when the shader cannot load
## (then a StandardMaterial3D stands in, labelled, never original art).
static func make_material(family: String, texture: Texture2D, tint: Color = Color.WHITE) -> Dictionary:
	var path := EMISSIVE_SHADER if family != "decal" else DECAL_SHADER
	var shader := load(path) as Shader
	if shader == null:
		var standard := StandardMaterial3D.new()
		standard.albedo_texture = texture
		standard.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
		standard.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
		standard.billboard_mode = BaseMaterial3D.BILLBOARD_PARTICLES
		return {"material": standard, "fallback": true}
	var material := ShaderMaterial.new()
	material.shader = shader
	material.set_shader_parameter("texture_diffuse", texture)
	if family == "decal":
		# jc_decal declares texture_diffuse + light_color only.
		material.set_shader_parameter("light_color", tint)
	else:
		# jc_emissive declares texture_diffuse + tint only.
		material.set_shader_parameter("tint", tint)
	return {"material": material, "fallback": false}


## Declared uniform names of one family, in shader declaration order.
static func material_uniforms(family: String) -> Array[String]:
	if family == "decal":
		return ["texture_diffuse", "light_color"]
	return ["texture_diffuse", "tint"]


## AtlasTexture over one frame of a decoded grid; the full texture when the
## grid is 1x1. Returns null without a texture.
static func atlas_texture(texture: Texture2D, columns: int, rows: int, frame: int) -> Texture2D:
	if texture == null:
		return null
	columns = maxi(1, columns)
	rows = maxi(1, rows)
	if columns * rows <= 1:
		return texture
	var frame_index: int = clampi(frame, 0, columns * rows - 1)
	var cell := Vector2(float(texture.get_width()) / float(columns),
		float(texture.get_height()) / float(rows))
	var atlas := AtlasTexture.new()
	atlas.atlas = texture
	atlas.region = Rect2(Vector2(float(frame_index % columns), float(frame_index / columns)) * cell,
		cell)
	return atlas


## The behaviour one event name prefers ("" for an unknown event).
static func event_behaviour(event_name: String) -> String:
	return String(EVENT_BEHAVIOURS.get(event_name, ""))


## Effect row for one event: the preferred documented stem first, then the
## first row of the event's behaviour ({} when absent).
static func effect_for(plan: Dictionary, event_name: String) -> Dictionary:
	var behaviour := event_behaviour(event_name)
	if behaviour.is_empty():
		return {}
	var rows: Array = plan.get("effects", []) + plan.get("sub_effects", [])
	var preferred := String(EVENT_PREFERRED.get(event_name, ""))
	if not preferred.is_empty():
		for row: Variant in rows:
			if row is Dictionary:
				var name := String((row as Dictionary).get("name", "")).get_slice(".", 0).to_lower()
				if name == preferred:
					return row
	for row: Variant in rows:
		if row is Dictionary and String((row as Dictionary).get("behaviour", "")) == behaviour:
			return row
	return {}


## The fallback row of one behaviour ({} when the plan has none).
static func fallback_for(plan: Dictionary, behaviour: String) -> Dictionary:
	for row: Variant in plan.get("fallbacks", []):
		if row is Dictionary and String((row as Dictionary).get("behaviour", "")) == behaviour:
			return row
	return {}


## Deterministic one-shot parameters for an event: decoded document values when
## the effect row has them, native fallback constants otherwise. Pure.
static func spawn_config(plan: Dictionary, event_name: String) -> Dictionary:
	var behaviour := event_behaviour(event_name)
	var effect := effect_for(plan, event_name)
	var fallback := fallback_for(plan, behaviour)
	var atlas: Dictionary = effect.get("atlas", {})
	var has: Dictionary = effect.get("has", {})
	var config: Dictionary = {
		"event": event_name,
		"behaviour": behaviour,
		"effect_name": String(effect.get("name", "")),
		"provenance": "decoded" if bool(has.get("document", false)) else "native_fallback",
		"atlas": atlas,
		"material": String(effect.get("material", "emissive")),
		"columns": int(atlas.get("columns", 1)),
		"rows": int(atlas.get("rows", 1)),
		"frame_count": int(atlas.get("frame_count", 1)),
		"additive": bool(effect.get("blend", {}).get("additive",
			atlas.get("additive", fallback.get("additive", false)))),
		"lifetime": float(effect.get("lifetime", fallback.get("lifetime", 0.5)))
			if bool(has.get("lifetime", false)) else float(fallback.get("lifetime", 0.5)),
		"size": float(effect.get("size", fallback.get("start_size", 0.2)))
			if bool(has.get("size", false)) else float(fallback.get("start_size", 0.2)),
		"end_size": float(fallback.get("end_size", 0.05)),
		"alpha": float(fallback.get("start_alpha", 0.8)),
		"gravity": Vector3(0.0, float(fallback.get("gravity", -9.8)), 0.0),
		"drag": float(fallback.get("drag", 2.0)),
		"max_per_burst": 96,
	}
	if bool(has.get("force", false)):
		config["gravity"] = Vector3(float(effect.get("force_lateral_a", 0.0)),
			float(effect.get("force_vertical", 0.0)),
			float(effect.get("force_lateral_b", 0.0)))
	if bool(has.get("animation", false)):
		config["animation"] = effect.get("animation", {})
	return config


## Spawns one one-shot emitter for an event under this node. Returns null when
## there is nothing to attach to (not inside a tree, headless display server) or
## the event is unknown. The caller owns the node (bounded by
## MAX_LIVE_EMITTERS, freed oldest-first here).
func spawn_event(event_name: String, position: Vector3,
		provider: Callable = Callable()) -> CPUParticles3D:
	if not is_inside_tree():
		return null
	if DisplayServer.get_name() == "headless":
		return null # headless-safe: no particle processing without a display
	var config := spawn_config(last_plan, event_name)
	if String(config.get("behaviour", "")).is_empty():
		return null
	var particles := CPUParticles3D.new()
	particles.name = "Particle_%s" % event_name
	particles.one_shot = true
	particles.emitting = false
	particles.amount = 16
	particles.lifetime = maxf(0.02, float(config["lifetime"]))
	particles.explosiveness = 1.0
	particles.direction = Vector3.UP
	particles.spread = 65.0
	particles.initial_velocity_min = 1.0
	particles.initial_velocity_max = 3.0
	particles.gravity = config["gravity"]
	particles.damping_min = float(config["drag"])
	particles.damping_max = float(config["drag"])
	particles.scale_amount_min = float(config["size"])
	particles.scale_amount_max = float(config["size"])
	particles.color = Color(1.0, 0.9, 0.7, float(config["alpha"]))
	particles.emission_shape = CPUParticles3D.EMISSION_SHAPE_SPHERE
	particles.emission_sphere_radius = 0.1
	var quad := QuadMesh.new()
	quad.size = Vector2(float(config["size"]), float(config["size"]))
	var atlas: Dictionary = config.get("atlas", {})
	var texture := _resolve_texture(provider, atlas)
	var family := String(config.get("material", "emissive"))
	var material_result := make_material(family, texture)
	var material: Material = material_result["material"]
	if material is ShaderMaterial and int(config["columns"]) * int(config["rows"]) > 1:
		var frame_texture := atlas_texture(texture, int(config["columns"]),
			int(config["rows"]), 0)
		material.set_shader_parameter("texture_diffuse", frame_texture)
	quad.material = material
	particles.mesh = quad
	add_child(particles)
	particles.global_position = position
	particles.emitting = true
	_live.append(particles)
	while _live.size() > MAX_LIVE_EMITTERS:
		var oldest: Variant = _live.pop_front()
		if oldest is Node and is_instance_valid(oldest):
			(oldest as Node).queue_free()
	particles.finished.connect(particles.queue_free)
	return particles



func _resolve_texture(provider: Callable, atlas: Dictionary) -> Texture2D:
	if provider.is_valid() and not atlas.is_empty():
		var texture: Variant = provider.call("atlas", String(atlas.get("texture", "")))
		if texture is Texture2D:
			return texture
	return null


func _base_size(effect: Dictionary, fallback: Dictionary) -> float:
	if bool(effect.get("has_size", false)):
		return maxf(0.01, float(effect.get("size", 0.2)))
	return maxf(0.01, float(fallback.get("start_size", 0.2)))
