extends "res://tests/test_case.gd"

const JCWaterFx = preload("res://scripts/water_fx.gd")

## W8.3 water contact presentation tests (godot/scripts/water_fx.gd):
##   - the kind-name mirror of just_godot::JcWaterFxKind;
##   - the decoded atlas identity plan (water_ring / particle_water / bubble)
##     and the native kind -> atlas mapping;
##   - the deterministic seed stream and the particle config derived from it
##     (same event -> same config; a different seed changes it; intensity
##     scales amount/alpha);
##   - texture resolution provenance: no bridge / unresolved atlas -> the
##     labelled native fallback, a resolved texture -> decoded;
##   - audio: the native candidate name request shape, "resolved" on an
##     accepting director stub, "bank_name_missing" on a rejecting one and
##     "audio_bridge_missing" without the bridge;
##   - spawn() is headless-safe: null without a scene root.
## No original assets: the atlases are never fetched here (the stub bridge
## returns synthetic textures).


class AudioStub:
	var disposition: String = "ok"
	var requests: Array = []

	func audio_play(request: Dictionary) -> Dictionary:
		requests.append(request)
		return {"disposition": disposition}


class TextureStub:
	var disposition: String = "resolved"
	var texture: Texture2D = null

	func water_particle_texture(_record_id: int, _source_name: String) -> Dictionary:
		return {
			"disposition": disposition,
			"texture": texture if disposition == "resolved" else null,
			"reason": "" if disposition == "resolved" else "record not in the archive",
		}


func _texture() -> ImageTexture:
	var image := Image.create(2, 2, false, Image.FORMAT_RGBA8)
	return ImageTexture.create_from_image(image)


func _event(kind: int, intensity: float = 0.5, seed: int = 12345) -> Dictionary:
	return {
		"kind": kind, "kind_name": JCWaterFx.kind_name(kind), "tick": 7,
		"position": [1.0, 2.0, 3.0], "intensity": intensity, "source": 0, "seed": seed,
	}


func test_kind_names_mirror_the_native_enum() -> void:
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_PLAYER_ENTER), "player_enter", "kind 0")
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_PLAYER_EXIT), "player_exit", "kind 1")
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_PLAYER_SWIM), "player_swim", "kind 2")
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_PROJECTILE_SPLASH), "projectile_splash",
			"kind 3")
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_BODY_SPLASH), "body_splash", "kind 4")
	expect_eq(JCWaterFx.kind_name(JCWaterFx.KIND_HULL_SPRAY), "hull_spray", "kind 5")
	expect_eq(JCWaterFx.kind_name(99), "unknown", "out-of-range reads unknown")


func test_texture_plan_keeps_the_decoded_atlas_ids() -> void:
	var ring: Dictionary = JCWaterFx.texture_plan(JCWaterFx.KIND_PROJECTILE_SPLASH)
	expect_eq(int(ring["record_id"]), 2679611970, "splash atlas is water_ring.dds")
	expect_eq(str(ring["file"]), "water_ring.dds", "splash atlas file")
	expect_eq(int(ring["columns"]), 4, "water_ring is a 4x1 atlas")
	expect_eq(str(ring["provenance"]), "decoded_identity", "the atlas identity is decoded")
	var bubble: Dictionary = JCWaterFx.texture_plan(JCWaterFx.KIND_PLAYER_SWIM)
	expect_eq(int(bubble["record_id"]), 4190819503, "swim atlas is bubble.dds")
	var spray: Dictionary = JCWaterFx.texture_plan(JCWaterFx.KIND_HULL_SPRAY)
	expect_eq(int(spray["record_id"]), 662255893, "spray atlas is particle_water.dds")


func test_particle_config_is_deterministic_from_the_seed() -> void:
	var first: Dictionary = JCWaterFx.particle_config(
			JCWaterFx.KIND_PROJECTILE_SPLASH, 0.8, 4242)
	var second: Dictionary = JCWaterFx.particle_config(
			JCWaterFx.KIND_PROJECTILE_SPLASH, 0.8, 4242)
	expect_eq(first, second, "same event -> same particle config")
	var other: Dictionary = JCWaterFx.particle_config(
			JCWaterFx.KIND_PROJECTILE_SPLASH, 0.8, 4243)
	expect_ne(int(other["frame"]), int(first["frame"]),
			"a different seed picks a different atlas frame (or at least config)")
	expect_eq(str(first["atlas"]), "water_ring", "splash uses the ring atlas")
	expect_true(bool(first["one_shot"]), "water contact emitters are one-shots")


func test_particle_config_scales_with_intensity() -> void:
	var weak: Dictionary = JCWaterFx.particle_config(JCWaterFx.KIND_BODY_SPLASH, 0.0, 9)
	var strong: Dictionary = JCWaterFx.particle_config(JCWaterFx.KIND_BODY_SPLASH, 1.0, 9)
	expect_true(int(strong["amount"]) > int(weak["amount"]), "intensity raises the amount")
	expect_true(float(strong["initial_velocity_max"]) > float(weak["initial_velocity_max"]),
			"intensity raises the burst speed")
	expect_true(float(strong["color"].a) > float(weak["color"].a), "intensity raises alpha")


func test_swim_uses_the_decoded_bubble_anchors() -> void:
	var config: Dictionary = JCWaterFx.particle_config(JCWaterFx.KIND_PLAYER_SWIM, 0.5, 7)
	expect_eq(str(config["atlas"]), "bubble", "swim bubbles use bubble.dds")
	expect_eq(float(config["lifetime"]), JCWaterFx.BUBBLE_LIFETIME,
			"bubble lifetime is the decoded 1.5 s anchor")
	expect_true(absf(float(config["gravity"].y) - JCWaterFx.BUBBLE_UPWARD_FORCE) < 0.0001,
			"the decoded upward force drives the bubble rise")
	var splash: Dictionary = JCWaterFx.particle_config(JCWaterFx.KIND_PLAYER_ENTER, 0.5, 7)
	expect_eq(float(splash["lifetime"]), JCWaterFx.RING_LIFETIME,
			"ring lifetime is the decoded 2.22656 s anchor")


func test_random_stream_is_a_pure_function_of_the_seed() -> void:
	var first: Array[float] = JCWaterFx.random_stream(99, 5)
	var second: Array[float] = JCWaterFx.random_stream(99, 5)
	expect_eq(first, second, "same seed -> same stream")
	var other: Array[float] = JCWaterFx.random_stream(100, 5)
	expect_ne(first, other, "different seed -> different stream")
	expect_eq(first.size(), 5, "the stream has the requested length")
	for value: float in first:
		expect_true(value >= 0.0 and value < 1.0, "stream values stay in [0,1)")


func test_texture_resolution_labels_the_fallback() -> void:
	var missing: Dictionary = JCWaterFx.resolve_texture(null, JCWaterFx.KIND_BODY_SPLASH)
	expect_eq(str(missing["provenance"]), "native_fallback", "no bridge -> native fallback")
	expect_eq(str(missing["reason"]), "no content bridge", "the fallback reason is labelled")
	var skipped_stub := TextureStub.new()
	skipped_stub.disposition = "skipped"
	var skipped: Dictionary = JCWaterFx.resolve_texture(
			skipped_stub, JCWaterFx.KIND_BODY_SPLASH)
	expect_eq(str(skipped["provenance"]), "native_fallback",
			"an unresolved atlas -> native fallback")
	var resolved_stub := TextureStub.new()
	resolved_stub.texture = _texture()
	var resolved: Dictionary = JCWaterFx.resolve_texture(
			resolved_stub, JCWaterFx.KIND_BODY_SPLASH)
	expect_eq(str(resolved["provenance"]), "decoded", "a resolved atlas is decoded")
	expect_true(resolved["texture"] is Texture2D, "the resolved texture is returned")


func test_audio_request_shape_and_labels() -> void:
	var event: Dictionary = _event(JCWaterFx.KIND_PROJECTILE_SPLASH)
	var request: Dictionary = JCWaterFx.audio_request(event)
	expect_eq(str(request["name"]), "water_splash", "the native candidate name")
	expect_eq(str(request["bus"]), "sfx", "splash plays on the sfx bus")
	expect_eq(str(request["dimension"]), "world_3d", "splash is a world sound")
	expect_eq(request["position"], Vector3(1.0, 2.0, 3.0), "the event position is passed")

	var accepted := AudioStub.new()
	var played: Dictionary = JCWaterFx.play_audio(accepted, event)
	expect_true(bool(played["played"]), "an accepting director plays the sound")
	expect_eq(str(played["label"]), "resolved", "the resolved label")
	expect_eq(accepted.requests.size(), 1, "one request reaches the director")

	var rejected := AudioStub.new()
	rejected.disposition = "sound_not_found"
	var skipped: Dictionary = JCWaterFx.play_audio(rejected, event)
	expect_false(bool(skipped["played"]), "an unknown bank name does not play")
	expect_eq(str(skipped["label"]), "bank_name_missing", "the skip is labelled")

	var no_bridge: Dictionary = JCWaterFx.play_audio(null, event)
	expect_eq(str(no_bridge["label"]), "audio_bridge_missing",
			"no bridge -> the labelled skip")
	var unknown: Dictionary = JCWaterFx.play_audio(accepted, _event(99))
	expect_eq(str(unknown["label"]), "no_sound_for_kind",
			"an unmapped kind is labelled")


func test_spawn_is_headless_safe() -> void:
	expect_eq(JCWaterFx.spawn(null, _event(JCWaterFx.KIND_PLAYER_ENTER), null), null,
			"no scene root -> no node")
	var detached := Node3D.new()
	var emitter: CPUParticles3D = JCWaterFx.spawn(
			detached, _event(JCWaterFx.KIND_PLAYER_ENTER), null)
	expect_eq(emitter, null, "a root outside the tree -> no node")
	detached.free()
	expect_eq(JCWaterFx.particle_config(99, 0.5, 1), {}, "an unknown kind has no config")


## The snapshot water_fx block shape through JCGameBridge (extension-gated:
## returns early when the binary is absent).
func test_water_fx_snapshot_shape_via_bridge() -> void:
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var bridge := ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null:
		return
	bridge.boot("")
	var block: Variant = (bridge.snapshot() as Dictionary).get("water_fx", null)
	if not (block is Dictionary):
		fail("snapshot carries a water_fx Dictionary")
		return
	var dictionary: Dictionary = block
	for key: String in ["count", "kind_counts", "events", "state_hash"]:
		expect_true(dictionary.has(key), "water_fx carries %s" % key)
	expect_eq(int(dictionary.get("count", -1)), 0, "no events at rest")
	expect_eq((dictionary.get("kind_counts", []) as Array).size(),
			JCWaterFx.KIND_NAMES.size(), "one count per kind")
	expect_eq(int(dictionary.get("state_hash", -1)), 0,
			"the block is zeroed before the first step")
