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


## The main scene's Audio node shape (godot/scenes/main.tscn): a plain Node
## with Music/Sfx/Dialogue children the bridge reuses instead of creating.
func _make_scene_roots() -> Array:
	var audio_root := Node.new()
	audio_root.name = "Audio"
	for player_name: String in ["Music", "Sfx", "Dialogue"]:
		var player := AudioStreamPlayer.new()
		player.name = player_name
		audio_root.add_child(player)
	var world_root := Node3D.new()
	if scene_tree != null:
		scene_tree.root.add_child(audio_root)
		scene_tree.root.add_child(world_root)
	return [audio_root, world_root]


## Busy-waits on the dummy audio driver (it mixes in its own thread) until the
## player's playback position passes `above`, or the deadline expires. Returns
## the last observed position. Deterministic in outcome: a bounded liveness
## check, never an exact position.
func _wait_position_above(player: AudioStreamPlayer, above: float, timeout_ms: int) -> float:
	var deadline := Time.get_ticks_msec() + timeout_ms
	var position := player.get_playback_position()
	while position <= above and Time.get_ticks_msec() < deadline:
		OS.delay_msec(10)
		position = player.get_playback_position()
	return position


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


# --- E3 frontend probe (docs/known-gaps-plan.md "E3. audio.frontend_unverified"):
# real bridge routing on the headless dummy audio driver, not a parallel mock.

func test_audio_bus_layout_probe() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_scene_roots()
	var attached: Dictionary = bridge.audio_attach(roots[0], roots[1])
	expect_eq(attached.get("disposition", ""), "ok", "audio roots attach")
	expect_eq(int(attached.get("two_d", 0)), 4, "one 2D player per bus channel")
	expect_eq(int(attached.get("three_d", 0)), 16, "the bounded 3D pool")
	expect_eq(String(AudioServer.get_bus_name(0)), "Master", "Master is the root bus")
	var sfx_index: int = AudioServer.get_bus_index("SFX")
	var music_index: int = AudioServer.get_bus_index("Music")
	var dialogue_index: int = AudioServer.get_bus_index("Dialogue")
	expect_true(sfx_index >= 0 and music_index >= 0 and dialogue_index >= 0,
		"SFX/Music/Dialogue buses exist after attach")
	expect_true(sfx_index < music_index and music_index < dialogue_index,
		"the category buses keep the plan's Master/SFX/Music/Dialogue order")
	for index: int in [sfx_index, music_index, dialogue_index]:
		if index >= 0:
			var send := String(AudioServer.get_bus_send(index))
			expect_true(send.is_empty() or send == "Master",
				"every category bus sends to the Master root (an empty send is Master)")
	var routed := {"Master": "Master", "Sfx": "SFX", "Music": "Music", "Dialogue": "Dialogue"}
	for node_name: String in routed:
		var player := roots[0].get_node_or_null(NodePath(node_name)) as AudioStreamPlayer
		expect_true(player != null, "the %s player exists" % node_name)
		if player != null:
			expect_eq(String(player.bus), routed[node_name], "the %s player is on its bus" % node_name)
	expect_eq(roots[1].get_child_count(), 16, "sixteen AudioStreamPlayer3D nodes under the world root")
	roots[0].queue_free()
	roots[1].queue_free()


func test_audio_resolved_clip_starts_player_on_its_bus() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_roots()
	bridge.audio_attach(roots[0], roots[1])
	bridge.audio_inject_bank("test.sab", _make_sab(70, 1, 22050, 44100))

	var sfx: Dictionary = bridge.audio_play(
		{"bank_slot": 70, "sample_index": 0, "bus": "sfx", "dimension": "ui_2d"})
	expect_eq(sfx.get("disposition", ""), "ok", "sfx clip plays")
	expect_eq(sfx.get("bus", ""), "SFX", "sfx routes to the SFX bus")
	var sfx_player := sfx.get("player", null) as AudioStreamPlayer
	expect_true(sfx_player != null, "the 2D SFX player is assigned")
	if sfx_player != null:
		expect_eq(String(sfx_player.bus), "SFX", "the player sits on the SFX bus")
		expect_eq(sfx_player.stream, sfx.get("stream", null), "the player carries the resolved stream")
		expect_true(sfx_player.playing, "the player is playing")
	expect_eq(int(sfx.get("poll", {}).get("started", 0)), 1, "the play poll started one voice")

	var music: Dictionary = bridge.audio_play({"bank_slot": 70, "sample_index": 0, "bus": "music"})
	expect_eq(music.get("bus", ""), "Music", "music routes to the Music bus")
	var music_player := roots[0].get_node_or_null(^"Music") as AudioStreamPlayer
	expect_true(music_player != null, "the scene Music player is reused")
	if music_player != null:
		expect_eq(String(music_player.bus), "Music", "the Music player sits on the Music bus")
		expect_true(music_player.playing, "music is playing")

	var dialogue: Dictionary = bridge.audio_play(
		{"bank_slot": 70, "sample_index": 0, "bus": "dialogue"})
	expect_eq(dialogue.get("bus", ""), "Dialogue", "dialogue routes to the Dialogue bus")
	var dialogue_player := roots[0].get_node_or_null(^"Dialogue") as AudioStreamPlayer
	expect_true(dialogue_player != null, "the scene Dialogue player is reused")
	if dialogue_player != null:
		expect_eq(String(dialogue_player.bus), "Dialogue", "the Dialogue player is on its bus")
		expect_true(dialogue_player.playing, "dialogue is playing")

	var world: Dictionary = bridge.audio_play({"bank_slot": 70, "sample_index": 0, "bus": "sfx"})
	expect_eq(world.get("dimension", ""), "world_3d", "sfx defaults to the 3D dimension")
	var world_player := world.get("player", null) as AudioStreamPlayer3D
	expect_true(world_player != null, "a 3D pool player is assigned")
	if world_player != null:
		expect_eq(String(world_player.bus), "SFX", "the 3D player sits on the SFX bus")
		expect_true(world_player.playing, "the 3D player is playing")
	bridge.audio_stop_all()
	roots[0].queue_free()
	roots[1].queue_free()


func test_audio_playback_position_advances_while_playing() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_roots()
	bridge.audio_attach(roots[0], roots[1])
	# Four seconds of mono PCM: long enough that the player cannot finish
	# during the bounded wait.
	bridge.audio_inject_bank("test.sab", _make_sab(71, 1, 22050, 22050 * 2 * 4))
	var played: Dictionary = bridge.audio_play(
		{"bank_slot": 71, "sample_index": 0, "bus": "sfx", "dimension": "ui_2d"})
	expect_eq(played.get("disposition", ""), "ok", "long clip plays")
	var player := played.get("player", null) as AudioStreamPlayer
	expect_true(player != null, "the 2D player is assigned")
	if player != null:
		expect_true(player.playing, "the player reports playing")
		var first := _wait_position_above(player, 0.0, 3000)
		expect_true(first > 0.0, "playback_position advances past zero on the dummy driver")
		var second := _wait_position_above(player, first, 3000)
		expect_true(second > first, "playback_position keeps advancing while playing")
		expect_true(player.playing, "the player is still playing after the advance")
	bridge.audio_stop_all()
	roots[0].queue_free()
	roots[1].queue_free()


func test_audio_music_replacement_retires_previous_voice() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_roots()
	bridge.audio_attach(roots[0], roots[1])
	bridge.audio_inject_bank("first.sab", _make_sab(72, 1, 22050, 22050 * 2 * 4))
	bridge.audio_inject_bank("second.sab", _make_sab(73, 1, 11025, 11025 * 2 * 4))

	var first: Dictionary = bridge.audio_play({"bank_slot": 72, "sample_index": 0, "bus": "music"})
	expect_eq(first.get("disposition", ""), "ok", "first music track starts")
	var music_player := roots[0].get_node_or_null(^"Music") as AudioStreamPlayer
	expect_true(music_player != null, "the Music player exists")
	if music_player == null:
		return
	var first_position := _wait_position_above(music_player, 0.0, 3000)
	expect_true(first_position > 0.0, "the first track advances before the switch")
	var second: Dictionary = bridge.audio_play({"bank_slot": 73, "sample_index": 0, "bus": "music"})
	expect_eq(second.get("disposition", ""), "ok", "the replacement track starts")
	expect_ne(int(second.get("voice_id", 0)), int(first.get("voice_id", 0)),
		"the replacement allocates a new voice id")
	expect_eq(int(second.get("poll", {}).get("started", 0)), 1,
		"the replacement poll started exactly one voice")
	expect_eq(int(bridge.audio_state().get("players", {}).get("music", 0)), 1,
		"one active music player after the switch")
	expect_ne(music_player.stream, first.get("stream", null),
		"the previous track no longer owns the Music player")
	expect_eq(music_player.stream, second.get("stream", null),
		"the Music player carries the replacement track")
	expect_true(music_player.playing, "the Music player keeps playing after the switch")
	# No player in the scene still carries the retired stream: the previous
	# voice was retired, not layered on a second player.
	var retired_stream: Variant = first.get("stream", null)
	var still_assigned := 0
	for child: Node in roots[0].get_children():
		if child is AudioStreamPlayer and (child as AudioStreamPlayer).stream == retired_stream:
			still_assigned += 1
	expect_eq(still_assigned, 0, "the retired music stream is assigned to no player")
	bridge.audio_stop_all()
	roots[0].queue_free()
	roots[1].queue_free()


func test_audio_missing_clip_is_a_structured_miss() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var roots: Array = _make_roots()
	bridge.audio_attach(roots[0], roots[1])
	bridge.audio_inject_bank("test.sab", _make_sab(74, 1, 22050, 128))
	var before: Dictionary = bridge.audio_state()

	var missing: Dictionary = bridge.audio_play({"bank_slot": 999, "sample_index": 0})
	expect_eq(missing.get("disposition", ""), "miss", "a missing bank slot is a structured miss")
	expect_eq(missing.get("error", {}).get("code", ""), "out_of_range", "the miss names out_of_range")
	expect_eq(int(missing.get("voice_id", -1)), 0, "a miss allocates no voice")
	expect_eq(missing.get("player", null), null, "a miss starts no player")
	expect_eq(missing.get("stream", null), null, "a miss builds no stream")
	expect_true((missing.get("poll", {}) as Dictionary).is_empty(),
		"a miss emits no player event to poll")

	var after: Dictionary = bridge.audio_state()
	expect_eq(int(after.get("director", {}).get("voices", -1)),
		int(before.get("director", {}).get("voices", 0)), "the miss leaves the voice count unchanged")
	expect_eq(int(after.get("director", {}).get("play_count", -1)),
		int(before.get("director", {}).get("play_count", 0)), "the miss is not counted as a play")
	expect_eq(int(after.get("cache", {}).get("size", -1)),
		int(before.get("cache", {}).get("size", 0)), "the miss is never cached")
	var polled: Dictionary = bridge.audio_poll()
	expect_eq(int(polled.get("skipped", -1)), 0, "the miss leaves no dangling skip event")
	expect_eq(int(polled.get("lost", -1)), 0, "no events are lost")
	roots[0].queue_free()
	roots[1].queue_free()


func test_audio_unstartable_voice_is_a_counted_skip() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	# 2D root only: the 3D pool is absent, so a resolved world voice has no
	# player to start on and the poll must count it as skipped.
	var audio_root := Node.new()
	if scene_tree != null:
		scene_tree.root.add_child(audio_root)
	var attached: Dictionary = bridge.audio_attach(audio_root, null)
	expect_eq(attached.get("disposition", ""), "ok", "the 2D-only binding attaches")
	expect_eq(int(attached.get("three_d", -1)), 0, "no 3D pool in this binding")
	bridge.audio_inject_bank("test.sab", _make_sab(75, 1, 22050, 128))

	var played: Dictionary = bridge.audio_play({"bank_slot": 75, "sample_index": 0, "bus": "sfx"})
	expect_eq(played.get("disposition", ""), "ok", "the director accepts the voice")
	expect_eq(played.get("dimension", ""), "world_3d", "the voice targets the 3D dimension")
	expect_eq(played.get("player", null), null, "there is no 3D player to start it on")
	expect_true(played.get("stream", null) is AudioStreamWAV, "the clip itself resolved")
	var poll: Dictionary = played.get("poll", {})
	expect_eq(int(poll.get("started", -1)), 0, "nothing started")
	expect_eq(int(poll.get("skipped", -1)), 1, "the unstartable voice is a counted skip")
	var state: Dictionary = bridge.audio_state()
	expect_eq(int(state.get("director", {}).get("voices", 0)), 1,
		"the director still holds the voice")
	expect_eq(int(state.get("players", {}).get("three_d", -1)), 0, "no 3D player exists")
	bridge.audio_stop_all()
	audio_root.queue_free()
