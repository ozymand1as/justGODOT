extends "res://tests/test_case.gd"

## W10 audio bridge tests (playability plan W10.1/W10.2): synthetic CSW2/CTF2
## bank bytes -> AudioStreamWAV construction, the deterministic clip/stream
## cache, bus assignment and player reuse, the music switch, the dialogue
## queue, listener storage and the headless-safe poll/no-content paths.
##
## Skip-guarded: without the native extension (ClassDB class JCGameBridge)
## every test returns early, so the pure-GDScript skeleton stays runnable on an
## empty checkout. Synthetic bytes only: no installation, no corpus, no audio
## device (players are configured; play() only runs inside the tree).

const SAB_VERSION_A := 0x02000010
const SOB_VERSION := 0x02000101


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)
	bytes.append((value >> 16) & 0xFF)
	bytes.append((value >> 24) & 0xFF)


## One CSW2 bank: one descriptor (channels/rate/data_bytes), 32-byte aligned
## payload filled with a deterministic ramp (docs/decoding-reference.md §9).
func _make_sab(slot: int, channels: int, rate: int, data_bytes: int) -> PackedByteArray:
	var alignment := 32
	var blocks: int = int(ceil(float(data_bytes) / float(alignment)))
	if blocks <= 0:
		blocks = 1
	var bytes := PackedByteArray()
	bytes.append_array("CSW2".to_ascii_buffer())
	_put_u32(bytes, SAB_VERSION_A)
	_put_u32(bytes, 1) # sample_count
	_put_u32(bytes, alignment)
	_put_u32(bytes, blocks)
	_put_u32(bytes, slot)
	_put_u32(bytes, 1) # is_file
	_put_u32(bytes, channels)
	_put_u32(bytes, rate)
	_put_u32(bytes, data_bytes)
	_put_u32(bytes, 0) # loop_start
	_put_u32(bytes, 0) # loop_end
	_put_u32(bytes, 0) # data_offset
	for i in blocks * alignment:
		bytes.append((i * 7 + 3) & 0xFF if i < data_bytes else 0)
	return bytes


## One CTF2 file: one object (kind 0, optional 3D block) with one sound item
## referencing `slot`/`sample`, plus its trailing name record.
func _make_sob(sob_name: String, slot: int, sample: int, with_3d: bool) -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("CTF2".to_ascii_buffer())
	_put_u32(bytes, SOB_VERSION)
	_put_u32(bytes, 1) # object_count
	_put_u32(bytes, 7) # group
	_put_u32(bytes, 1 if with_3d else 0) # type (bit 0 = 3D block)
	_put_u32(bytes, 0) # flags
	_put_u32(bytes, 0) # gain
	for i in 5: # +0x0C..+0x1F unknown base low bytes
		_put_u32(bytes, 0)
	_put_u32(bytes, 1) # item_count
	for i in 2: # +0x24..+0x2B unknown base high bytes
		_put_u32(bytes, 0)
	if with_3d:
		var block := PackedByteArray()
		block.resize(64)
		block.encode_float(0x1C, 10.0) # min distance
		block.encode_float(0x24, 50.0) # max distance
		block.encode_float(0x28, 1.0) # rolloff
		bytes.append_array(block)
	_put_u32(bytes, 0) # loop flag
	_put_u32(bytes, slot)
	_put_u32(bytes, sample)
	_put_u32(bytes, 0) # level
	_put_u32(bytes, 0) # cents
	_put_u32(bytes, 0) # random cents
	_put_u32(bytes, 0) # random level
	_put_u32(bytes, 0) # name index
	_put_u32(bytes, sob_name.length())
	bytes.append_array(sob_name.to_ascii_buffer())
	return bytes


func _make_roots() -> Array:
	var audio_root := Node.new()
	var world_root := Node3D.new()
	if scene_tree != null:
		scene_tree.root.add_child(audio_root)
		scene_tree.root.add_child(world_root)
	return [audio_root, world_root]


func test_inject_and_play_builds_audio_stream_wav() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var injected: Dictionary = bridge.audio_inject_bank("test.sab", _make_sab(55, 1, 22050, 200))
	expect_eq(injected.get("disposition", ""), "ok", "synthetic CSW2 bank is accepted")
	expect_eq(injected.get("kind", ""), "sab", "the bank is labelled sab")
	expect_eq(int(injected.get("samples", 0)), 1, "one descriptor")

	var played: Dictionary = bridge.audio_play({"bank_slot": 55, "sample_index": 0})
	expect_eq(played.get("disposition", ""), "ok", "slot play succeeds")
	expect_eq(int(played.get("rate", 0)), 22050, "rate comes from the descriptor")
	expect_eq(int(played.get("channels", 0)), 1, "mono descriptor")
	expect_eq(int(played.get("frames", 0)), 100, "200 bytes / 2 = 100 frames")
	var stream: Variant = played.get("stream", null)
	expect_true(stream is AudioStreamWAV, "the clip is an AudioStreamWAV")
	if stream is AudioStreamWAV:
		expect_eq(stream.mix_rate, 22050, "stream mix rate")
		expect_eq(stream.format, AudioStreamWAV.FORMAT_16_BITS, "S16LE stream format")
		expect_false(stream.stereo, "mono stream")
		expect_eq(stream.data.size(), 200, "PCM bytes copied verbatim")


func test_loop_override_sets_forward_loop() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.audio_inject_bank("test.sab", _make_sab(56, 1, 11025, 64))
	var played: Dictionary = bridge.audio_play({"bank_slot": 56, "sample_index": 0, "loop": true})
	expect_eq(played.get("disposition", ""), "ok", "looped play succeeds")
	var stream: Variant = played.get("stream", null)
	expect_true(stream is AudioStreamWAV, "looped clip is a stream")
	if stream is AudioStreamWAV:
		expect_eq(stream.loop_mode, AudioStreamWAV.LOOP_FORWARD, "forward loop mode")
		expect_eq(stream.loop_begin, 0, "loop starts at frame 0")
		expect_eq(stream.loop_end, 32, "whole 32-frame sample loops")


func test_clip_cache_is_deterministic_and_misses_are_structured() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.audio_inject_bank("test.sab", _make_sab(57, 2, 32000, 400))
	var first: Dictionary = bridge.audio_play({"bank_slot": 57, "sample_index": 0})
	var second: Dictionary = bridge.audio_play({"bank_slot": 57, "sample_index": 0})
	expect_eq(first.get("disposition", ""), "ok", "first play")
	expect_eq(second.get("disposition", ""), "ok", "second play")
	var state: Dictionary = bridge.audio_state()
	var cache: Dictionary = state.get("cache", {})
	expect_eq(int(cache.get("size", 0)), 1, "one cached clip for one source")
	expect_eq(int(cache.get("hits", 0)), 1, "the second play hits")
	expect_eq(int(cache.get("misses", 0)), 1, "the first play misses")
	expect_eq(int(state.get("streams", 0)), 1, "one shared stream")

	var missing: Dictionary = bridge.audio_play({"bank_slot": 999, "sample_index": 0})
	expect_eq(missing.get("disposition", ""), "miss", "missing slot is a structured miss")
	var error: Dictionary = missing.get("error", {})
	expect_eq(error.get("code", ""), "out_of_range", "miss carries out_of_range")
	expect_eq(int(bridge.audio_state().get("cache", {}).get("size", 0)), 1,
		"a failed request is never cached")


func test_bus_assignment_player_reuse_and_music_switch() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_roots()
	var attached: Dictionary = bridge.audio_attach(roots[0], roots[1])
	expect_eq(attached.get("disposition", ""), "ok", "audio roots attach")
	bridge.audio_inject_bank("test.sab", _make_sab(58, 1, 22050, 64))

	var sfx: Dictionary = bridge.audio_play(
		{"bank_slot": 58, "sample_index": 0, "bus": "sfx", "dimension": "ui_2d"})
	expect_eq(sfx.get("disposition", ""), "ok", "sfx play")
	expect_eq(sfx.get("bus", ""), "SFX", "sfx routes to the SFX bus")
	var sfx_player: Variant = sfx.get("player", null)
	expect_true(sfx_player is AudioStreamPlayer, "a 2D player is assigned for ui_2d")
	var world: Dictionary = bridge.audio_play({"bank_slot": 58, "sample_index": 0, "bus": "sfx"})
	expect_eq(world.get("dimension", ""), "world_3d", "sfx defaults to the 3D dimension")
	expect_true(world.get("player", null) is AudioStreamPlayer3D,
		"a world voice takes the 3D pool")

	var music_a: Dictionary = bridge.audio_play({"bank_slot": 58, "sample_index": 0, "bus": "music"})
	expect_eq(music_a.get("bus", ""), "Music", "music routes to the Music bus")
	var music_b: Dictionary = bridge.audio_play({"bank_slot": 58, "sample_index": 0, "bus": "music"})
	expect_eq(music_b.get("disposition", ""), "ok", "second music start")
	var music_node: Node = roots[0].get_node_or_null(^"Music")
	expect_true(music_node is AudioStreamPlayer, "the scene Music player is reused")
	if music_node is AudioStreamPlayer:
		expect_eq(music_node.stream, music_b.get("stream", null), "the switch replaces the track")
	var state: Dictionary = bridge.audio_state()
	expect_eq(int(state.get("players", {}).get("music", 0)), 1, "one active music voice")

	var dialogue_a: Dictionary = bridge.audio_play(
		{"bank_slot": 58, "sample_index": 0, "bus": "dialogue"})
	expect_eq(dialogue_a.get("disposition", ""), "ok", "first dialogue line")
	var dialogue_b: Dictionary = bridge.audio_play(
		{"bank_slot": 58, "sample_index": 0, "bus": "dialogue"})
	expect_eq(dialogue_b.get("disposition", ""), "ok", "second dialogue line is accepted")
	expect_eq(int(bridge.audio_state().get("queues", {}).get("two_d", 0)), 1,
		"the second dialogue line queues FIFO")
	roots[0].queue_free()
	roots[1].queue_free()


func test_sob_name_resolution_carries_3d_attenuation() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	bridge.audio_inject_bank("test.sab", _make_sab(66, 1, 22050, 128))
	bridge.audio_inject_bank("test.sob", _make_sob("mission_sheldon_m01_39", 66, 0, true))
	var played: Dictionary = bridge.audio_play({"name": "mission_sheldon_m01_39"})
	expect_eq(played.get("disposition", ""), "ok", "name resolution succeeds")
	expect_eq(played.get("sound_name", ""), "mission_sheldon_m01_39", "sob name kept verbatim")
	expect_eq(played.get("dimension", ""), "world_3d", "sfx defaults to 3D")
	var state: Dictionary = bridge.audio_state()
	expect_eq(int(state.get("director", {}).get("voices", 0)), 1, "one director voice")


func test_listener_transform_is_stored() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var transform := Transform3D(Basis(), Vector3(1.0, 2.0, 3.0))
	var stored: Dictionary = bridge.audio_set_listener(transform)
	expect_eq(float(stored.get("x", 0.0)), 1.0, "listener x")
	expect_eq(float(stored.get("y", 0.0)), 2.0, "listener y")
	expect_eq(float(stored.get("z", 0.0)), 3.0, "listener z")
	var listener: Dictionary = bridge.audio_state().get("listener", {})
	expect_eq(float(listener.get("z", 0.0)), 3.0, "state reports the listener")


func test_poll_without_roots_is_headless_safe() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var polled: Dictionary = bridge.audio_poll()
	expect_eq(polled.get("disposition", ""), "ok", "poll without players is ok")
	expect_eq(int(polled.get("started", -1)), 0, "nothing to start")
	var stopped: Dictionary = bridge.audio_stop_all()
	expect_eq(stopped.get("disposition", ""), "ok", "stop_all is total")


func test_load_bank_without_content_is_structured() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.audio_load_bank("DLG_ENG_M01.sab")
	expect_eq(result.get("disposition", ""), "error", "no content service")
	var error: Dictionary = result.get("error", {})
	expect_eq(error.get("code", ""), "invalid_argument", "structured bridge rejection")


func test_malformed_bank_bytes_are_rejected() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var garbage := PackedByteArray([1, 2, 3, 4, 5, 6, 7, 8])
	var result: Dictionary = bridge.audio_inject_bank("junk", garbage)
	expect_eq(result.get("disposition", ""), "error", "unknown magic is rejected")
	var census: Dictionary = bridge.audio_bank_census()
	expect_eq(int(census.get("sab_banks", -1)), 0, "nothing was stored")
	expect_eq(int(census.get("sob_files", -1)), 0, "nothing was stored")
