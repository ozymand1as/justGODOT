extends RefCounted

## W8.3 water contact particles + audio presentation (NATIVE mapping).
##
## Input: one `water_fx` event Dictionary from the phase-12 snapshot
## (JCWaterFxEvent serialized by JCGameBridge: kind, kind_name, tick,
## position[3], intensity, source, seed) plus an optional JCGameBridge.
## Output: deterministic particle parameter Dictionaries, a resolved texture
## plan and an audio request; spawn() builds a CPUParticles3D one-shot when a
## scene root is supplied. No wall clock, no global RNG: every parameter is
## derived from the event's seed with a splitmix-style integer stream.
##
## Provenance (docs/decoding-reference.md section 5.9):
##  - DECODED atlas identities: water_ring.dds (record 2679611970, 512x128,
##    4x1 grid), particle_water.dds (record 662255893, 128x128) and bubble.dds
##    (record 4190819503, 256x256); the water ring effect `water_rings`
##    (record 2679611970, lifetime 2.22656 s) and the bubble `360_water_6_1`
##    (record 4190819503, lifetime 1.5 s, upward force 1.398).
##  - NATIVE (labelled, never decoded): the event-kind -> emitter mapping, the
##    atlas frame choice, every particle count/speed/scale/colour curve, and
##    every audio bank name. No shipped water-contact sound table is decoded,
##    so a sound plays only when the audio director resolves the candidate
##    name; otherwise it is a counted, labelled skip.
##
## Headless-safe: spawn() returns null without a scene root (or in a headless
## display server), so tests and bare-root runs only exercise the pure
## mappings below.

# Kind ordinals mirror just_godot::JcWaterFxKind (src/runtime/water_fx.hpp).
const KIND_PLAYER_ENTER: int = 0
const KIND_PLAYER_EXIT: int = 1
const KIND_PLAYER_SWIM: int = 2
const KIND_PROJECTILE_SPLASH: int = 3
const KIND_BODY_SPLASH: int = 4
const KIND_HULL_SPRAY: int = 5

const KIND_NAMES: Array[String] = [
	"player_enter", "player_exit", "player_swim",
	"projectile_splash", "body_splash", "hull_spray",
]

## Decoded atlas identities (section 5.9): the content record id, the shipped
## file name and the frame grid the presentation slices.
const ATLASES: Dictionary = {
	"water_ring": {"record": 2679611970, "file": "water_ring.dds", "columns": 4, "rows": 1},
	"particle_water": {"record": 662255893, "file": "particle_water.dds", "columns": 1, "rows": 1},
	"bubble": {"record": 4190819503, "file": "bubble.dds", "columns": 1, "rows": 1},
}

## Decoded effect lifetimes (section 5.9): the water ring 2.22656 s and the
## bubble 1.5 s with upward force 1.398. The native mapping below reuses the
## values as the emitter anchors (the mapping itself is native).
const RING_LIFETIME: float = 2.22656
const BUBBLE_LIFETIME: float = 1.5
const BUBBLE_UPWARD_FORCE: float = 1.398
## Native spray lifetime (no decoded hull-spray effect exists).
const SPRAY_LIFETIME: float = 0.45

## Native candidate sound names, one per event kind. No shipped water-contact
## sound mapping is decoded: the audio director resolves the name or the play
## is a labelled skip.
const SPLASH_SOUND_NAMES: Dictionary = {
	KIND_PLAYER_ENTER: "water_splash",
	KIND_PLAYER_EXIT: "water_splash",
	KIND_PLAYER_SWIM: "water_swim",
	KIND_PROJECTILE_SPLASH: "water_splash",
	KIND_BODY_SPLASH: "water_splash",
	KIND_HULL_SPRAY: "water_spray",
}

## Live one-shot cap the caller applies (bounded presentation).
const MAX_LIVE_EMITTERS: int = 12

const DEFAULT_SEED: int = 0x2545F4914F6CDD1D


## Stable lowercase kind name; out-of-range reads "unknown".
static func kind_name(kind: int) -> String:
	if kind < 0 or kind >= KIND_NAMES.size():
		return "unknown"
	return KIND_NAMES[kind]


## W2.7: the particle-layer event name one water event kind prefers (native
## mapping mirroring JcParticleEvent). "" for an unknown kind.
static func plan_event_name(kind: int) -> String:
	match kind:
		KIND_PLAYER_ENTER, KIND_PLAYER_EXIT, KIND_PROJECTILE_SPLASH, KIND_BODY_SPLASH:
			return "water_ring"
		KIND_PLAYER_SWIM:
			return "water_bubble"
		KIND_HULL_SPRAY:
			return "water_spray"
	return ""


## Decoded atlas identity for one event kind: {atlas, record_id, file, columns,
## rows, provenance}. The identity is decoded; the kind -> atlas choice is
## native.
static func texture_plan(kind: int) -> Dictionary:
	var atlas := "particle_water"
	match kind:
		KIND_PLAYER_ENTER, KIND_PLAYER_EXIT, KIND_PROJECTILE_SPLASH, KIND_BODY_SPLASH:
			atlas = "water_ring"
		KIND_PLAYER_SWIM:
			atlas = "bubble"
		KIND_HULL_SPRAY:
			atlas = "particle_water"
	var entry: Dictionary = ATLASES[atlas]
	return {
		"atlas": atlas,
		"record_id": int(entry["record"]),
		"file": str(entry["file"]),
		"columns": int(entry["columns"]),
		"rows": int(entry["rows"]),
		"provenance": "decoded_identity",
	}


## One deterministic float stream in [0,1) from the event seed (xorshift64 on
## 64-bit GDScript ints; identical seeds give identical streams on every host).
static func random_stream(seed: int, count: int) -> Array[float]:
	var values: Array[float] = []
	var state: int = seed
	if state == 0:
		state = DEFAULT_SEED
	for _index: int in range(maxi(0, count)):
		state ^= state << 13
		state ^= state >> 7
		state ^= state << 17
		values.append(float(state & 0xFFFFFFFF) / 4294967296.0)
	return values


## Deterministic particle parameters for one event kind, scaled by intensity
## (0..1) and jittered by the event seed. Empty for an unknown kind.
##
## W2.7 (additive): `effect_plan` is one effect row from the particle plan
## Dictionary (JCGameBridge.particle_plan_report()["effects"]). When it carries
## decoded document values they replace the native curves below; an empty row
## keeps the W8.3 behaviour exactly. The returned Dictionary keeps every W8.3
## key and only adds `atlas_columns`, `atlas_rows`, `atlas_record`,
## `animation` and `plan_provenance`.
static func particle_config(kind: int, intensity: float, seed: int,
		effect_plan: Dictionary = {}) -> Dictionary:
	var scale: float = clampf(intensity, 0.0, 1.0)
	var randoms: Array[float] = random_stream(seed, 6)
	var plan: Dictionary = texture_plan(kind)
	var frame_count: int = int(plan["columns"]) * int(plan["rows"])
	var frame: int = int(randoms[0] * float(frame_count)) % maxi(1, frame_count)
	var config: Dictionary = {
		"kind": kind,
		"kind_name": kind_name(kind),
		"atlas": plan["atlas"],
		"frame": frame,
		"seed": seed,
		"one_shot": true,
	}
	match kind:
		KIND_PLAYER_ENTER, KIND_PLAYER_EXIT, KIND_PROJECTILE_SPLASH, KIND_BODY_SPLASH:
			# Ring + droplet burst at the contact point (native curve).
			config["emitter"] = "ring"
			config["amount"] = 6 + int(scale * 10.0)
			config["lifetime"] = RING_LIFETIME
			config["explosiveness"] = 1.0
			config["direction"] = Vector3.UP
			config["spread"] = 65.0
			config["initial_velocity_min"] = 1.5
			config["initial_velocity_max"] = 3.5 + 2.0 * scale
			config["gravity"] = Vector3(0.0, -9.8, 0.0)
			config["scale_min"] = 0.35
			config["scale_max"] = 0.9 + 0.3 * scale
			config["color"] = Color(0.75, 0.85, 0.95, 0.35 + 0.45 * scale)
			config["additive"] = false
		KIND_PLAYER_SWIM:
			# Bubble trail from the swimmer (the decoded bubble anchor).
			config["emitter"] = "bubble"
			config["amount"] = 3 + int(scale * 5.0)
			config["lifetime"] = BUBBLE_LIFETIME
			config["explosiveness"] = 0.4
			config["direction"] = Vector3.UP
			config["spread"] = 25.0
			config["initial_velocity_min"] = 0.4
			config["initial_velocity_max"] = 1.0
			config["gravity"] = Vector3(0.0, BUBBLE_UPWARD_FORCE, 0.0)
			config["scale_min"] = 0.15
			config["scale_max"] = 0.4
			config["color"] = Color(0.8, 0.9, 1.0, 0.5)
			config["additive"] = false
		KIND_HULL_SPRAY:
			# Native bow spray: fast droplets thrown sideways and down.
			config["emitter"] = "spray"
			config["amount"] = 8 + int(scale * 12.0)
			config["lifetime"] = SPRAY_LIFETIME
			config["explosiveness"] = 0.8
			config["direction"] = Vector3(0.6, 0.35, 0.0).normalized()
			config["spread"] = 55.0
			config["initial_velocity_min"] = 2.0
			config["initial_velocity_max"] = 5.0 + 2.0 * scale
			config["gravity"] = Vector3(0.0, -9.8, 0.0)
			config["scale_min"] = 0.2
			config["scale_max"] = 0.5
			config["color"] = Color(0.85, 0.92, 1.0, 0.45 + 0.3 * scale)
			config["additive"] = false
		_:
			return {}
	return apply_effect_plan(config, effect_plan)


## W2.7 overlay: replaces native curves with decoded document values when the
## plan row has them. Never removes a W8.3 key; an empty/failed row returns the
## config unchanged with plan_provenance "native".
static func apply_effect_plan(config: Dictionary, effect_plan: Dictionary) -> Dictionary:
	var identity: Dictionary = texture_plan(int(config.get("kind", -1)))
	config["atlas_columns"] = int(identity.get("columns", 0))
	config["atlas_rows"] = int(identity.get("rows", 0))
	config["atlas_record"] = 0
	config["plan_provenance"] = "native"
	if effect_plan.is_empty():
		return config
	var has: Dictionary = effect_plan.get("has", {})
	var applied := false
	if bool(has.get("lifetime", false)) and float(effect_plan.get("lifetime", 0.0)) > 0.0:
		config["lifetime"] = float(effect_plan["lifetime"])
		applied = true
	if bool(has.get("blend", false)):
		config["additive"] = bool(effect_plan.get("blend", {}).get("additive", false))
		applied = true
	if bool(has.get("animation", false)):
		config["animation"] = effect_plan.get("animation", {})
		applied = true
	var atlas: Dictionary = effect_plan.get("atlas", {})
	if not atlas.is_empty():
		config["atlas_columns"] = int(atlas.get("columns", 1))
		config["atlas_rows"] = int(atlas.get("rows", 1))
		config["atlas_record"] = int(atlas.get("record_id", 0))
		applied = true
	if applied:
		config["plan_provenance"] = "decoded"
	return config


## Resolves the atlas texture through the bridge (JCGameBridge.
## water_particle_texture: decoded DDS from the shipped archive). Returns
## {texture, provenance, reason, record_id, frame, columns, rows}: provenance is
## "decoded" when the atlas resolved, else "native_fallback" (the emitter then
## draws an untextured coloured quad, never fabricated original art).
static func resolve_texture(bridge: Variant, kind: int) -> Dictionary:
	var plan: Dictionary = texture_plan(kind)
	var result: Dictionary = {
		"texture": null,
		"provenance": "native_fallback",
		"reason": "",
		"record_id": plan["record_id"],
		"columns": plan["columns"],
		"rows": plan["rows"],
	}
	if bridge == null or not bridge.has_method("water_particle_texture"):
		result["reason"] = "no content bridge"
		return result
	var decoded: Variant = bridge.water_particle_texture(int(plan["record_id"]), str(plan["file"]))
	if not (decoded is Dictionary):
		result["reason"] = "bridge returned no dictionary"
		return result
	var block: Dictionary = decoded
	if str(block.get("disposition", "")) != "resolved":
		result["reason"] = str(block.get("reason", "atlas not resolved"))
		return result
	var texture: Variant = block.get("texture", null)
	if not (texture is Texture2D):
		result["reason"] = "bridge returned no texture"
		return result
	result["texture"] = texture
	result["provenance"] = "decoded"
	return result


## The audio request for one event: the native candidate name, the sfx bus, the
## world-3d dimension and the event position. The director resolves the name;
## an unknown name is a labelled skip at play_audio().
static func audio_request(event: Dictionary) -> Dictionary:
	var kind: int = int(event.get("kind", -1))
	var request: Dictionary = {
		"name": str(SPLASH_SOUND_NAMES.get(kind, "")),
		"bus": "sfx",
		"dimension": "world_3d",
		"priority": 4,
	}
	var position: Variant = event.get("position", null)
	if position is Array and (position as Array).size() == 3:
		request["position"] = Vector3(
			float(position[0]), float(position[1]), float(position[2]))
	return request


## Plays one event's splash sound through the W10 audio bridge when the bank
## holds the candidate name. Returns {played, name, label}: label is "resolved"
## on success, "no_sound_for_kind" for an unmapped kind, "audio_bridge_missing"
## without the bridge and "bank_name_missing" when the director rejects it.
static func play_audio(bridge: Variant, event: Dictionary) -> Dictionary:
	var request: Dictionary = audio_request(event)
	var sound_name: String = str(request.get("name", ""))
	if sound_name.is_empty():
		return {"played": false, "name": sound_name, "label": "no_sound_for_kind"}
	if bridge == null or not bridge.has_method("audio_play"):
		return {"played": false, "name": sound_name, "label": "audio_bridge_missing"}
	var played: Variant = bridge.audio_play(request)
	var ok: bool = played is Dictionary and str((played as Dictionary).get("disposition", "")) == "ok"
	return {"played": ok, "name": sound_name,
		"label": "resolved" if ok else "bank_name_missing"}


## Builds (but does not start) one CPUParticles3D one-shot for an event under
## `root`. Returns null when there is nothing to attach to (no root, not in the
## tree, headless display server) or the kind is unknown. The caller owns the
## node and frees it on `finished` (bounded by MAX_LIVE_EMITTERS).
static func spawn(root: Node3D, event: Dictionary, bridge: Variant,
		effect_plan: Dictionary = {}) -> CPUParticles3D:
	if root == null or not root.is_inside_tree():
		return null
	if DisplayServer.get_name() == "headless":
		return null  # headless-safe: no particle processing without a display
	var config: Dictionary = particle_config(
		int(event.get("kind", -1)), float(event.get("intensity", 0.0)),
		int(event.get("seed", 0)), effect_plan)
	if config.is_empty():
		return null
	var particles := CPUParticles3D.new()
	particles.name = "WaterFx_%s" % str(config["kind_name"])
	particles.one_shot = true
	particles.emitting = false
	particles.amount = int(config["amount"])
	particles.lifetime = float(config["lifetime"])
	particles.explosiveness = float(config["explosiveness"])
	particles.direction = config["direction"]
	particles.spread = float(config["spread"])
	particles.initial_velocity_min = float(config["initial_velocity_min"])
	particles.initial_velocity_max = float(config["initial_velocity_max"])
	particles.gravity = config["gravity"]
	particles.scale_amount_min = float(config["scale_min"])
	particles.scale_amount_max = float(config["scale_max"])
	particles.color = config["color"]
	particles.emission_shape = CPUParticles3D.EMISSION_SHAPE_SPHERE
	particles.emission_sphere_radius = 0.15
	var quad := QuadMesh.new()
	quad.size = Vector2(0.4, 0.4)
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	material.vertex_color_use_as_albedo = true
	material.billboard_mode = BaseMaterial3D.BILLBOARD_PARTICLES
	material.albedo_color = config["color"]
	material.blend_mode = (BaseMaterial3D.BLEND_MODE_ADD if bool(config["additive"])
		else BaseMaterial3D.BLEND_MODE_MIX)
	var texture: Dictionary = resolve_texture(bridge, int(config["kind"]))
	if texture.get("texture") is Texture2D:
		material.albedo_texture = texture["texture"]
		var columns: int = int(config.get("atlas_columns", 0))
		if columns <= 0:
			columns = maxi(1, int(texture.get("columns", 1)))
		var rows: int = int(config.get("atlas_rows", 0))
		if rows <= 0:
			rows = maxi(1, int(texture.get("rows", 1)))
		var frame: int = int(config["frame"])
		if columns * rows > 1:
			material.uv1_scale = Vector3(1.0 / float(columns), 1.0 / float(rows), 1.0)
			material.uv1_offset = Vector3(
				float(frame % columns) / float(columns),
				float(frame / columns) / float(rows), 0.0)
	quad.material = material
	particles.mesh = quad
	root.add_child(particles)
	var position: Variant = event.get("position", null)
	if position is Array and (position as Array).size() == 3:
		particles.global_position = Vector3(
			float(position[0]), float(position[1]), float(position[2]))
	particles.emitting = true
	return particles
