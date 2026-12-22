extends "res://tests/test_case.gd"

## W11.1 FMV playback layer tests (playability plan W11.1): manifest parsing
## (GDScript schema mirror and, when the extension is loaded, the native
## fmv_manifest_summary seam), the mission-clock timing helpers with
## wall_start as a parameter, the fixed-tick presentation cursor, skip input,
## the observe/stop command-state edges, the labelled missing-content path,
## per-track AudioStreamWAV loading and the "decode never advances mission
## state" invariant (the layer only calls pure helpers and never a mutating
## mission/bridge method).
##
## No real video: synthetic metadata.json text and a tiny generated PCM wav
## fixture in a temp directory. The layer is a plain Node, so the suite runs
## without content, display or corpus; the native-seam assertions run only
## when JCGameBridge is loaded (skip otherwise).

const JCMovieLayer = preload("res://scripts/movie_layer.gd")

const FPS_NUM := 2997
const FPS_DEN := 100


## A pure-helper spy: implements only the four documented FMV helpers and
## records any mission-mutating call the layer must never make.
class SpyTiming extends RefCounted:
	var summary: Dictionary = {}
	var pure_calls: Array[String] = []
	var mutating_calls: Array[String] = []
	## Arguments of the last fmv_frame_due_wall_time call, so a test can pin
	## that wall_start reaches the native timing helper unchanged.
	var frame_due_args: Array = []

	func fmv_manifest_summary(_text: String) -> Dictionary:
		pure_calls.append("fmv_manifest_summary")
		return {"disposition": "ok", "manifest": summary, "error": {}}

	func fmv_mission_steps(duration_seconds: float) -> int:
		pure_calls.append("fmv_mission_steps")
		return int(floor(duration_seconds * 120.0 + 0.5))

	func fmv_frame_due_wall_time(frame: int, fps_num: int, fps_den: int,
			wall_start: float) -> float:
		pure_calls.append("fmv_frame_due_wall_time")
		frame_due_args = [frame, fps_num, fps_den, wall_start]
		return wall_start + float(frame) * float(fps_den) / float(fps_num)

	func fmv_decode_next(frames_decoded: int, frame_count: int) -> Dictionary:
		pure_calls.append("fmv_decode_next")
		var next: int = mini(frames_decoded + 1, frame_count)
		return {"frames_decoded": next, "finished": next >= frame_count}

	func process_token(_token: Variant) -> int:
		mutating_calls.append("process_token")
		return 0

	func movie_finish(_skipped: bool) -> Dictionary:
		mutating_calls.append("movie_finish")
		return {}


func _put_u16(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)


func _put_u32(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)
	bytes.append((value >> 16) & 0xFF)
	bytes.append((value >> 24) & 0xFF)


## One synthetic converted-movie manifest (the metadata.json schema, fixed
## field order). 247 frames @ 2997/100 = 8.2416 s -> 989 mission steps.
func _manifest(frame_count: int = 247) -> Dictionary:
	return {
		"schema_version": 1,
		"source_path": "PC/FMV/M01Intro.bik",
		"source_hash": "0x0123456789abcdef",
		"frame_width": 1280,
		"frame_height": 720,
		"frame_count": frame_count,
		"fps_num": FPS_NUM,
		"fps_den": FPS_DEN,
		"duration_seconds": float(frame_count) * float(FPS_DEN) / float(FPS_NUM),
		"video_output_name": "video.webm",
		"video_size": 4096,
		"video_content_hash": "0x00000000000000aa",
		"ffmpeg_version": "ffmpeg version synthetic",
		"audio_tracks": [{
			"source_index": 1,
			"output_name": "audio-1.wav",
			"sample_rate": 48000,
			"channels": 2,
			"size": 128,
			"content_hash": "0x00000000000000bb",
		}],
	}


func _manifest_text(frame_count: int = 247) -> String:
	return JSON.stringify(_manifest(frame_count)) + "\n"


## Manifest for the codec-free frame backend (W14.24): the video entry is the
## zero-based frame pattern, backend "frames" and one hash per frame.
func _frames_manifest(frame_count: int = 12) -> Dictionary:
	var manifest: Dictionary = _manifest(frame_count)
	manifest["video_output_name"] = "frames/%05d.jpg"
	manifest["backend"] = "frames"
	var hashes: Array = []
	for index: int in range(frame_count):
		hashes.append("0x%016x" % (0x1000000000000000 + index))
	manifest["frame_hashes"] = hashes
	return manifest


func _frames_manifest_text(frame_count: int = 12) -> String:
	return JSON.stringify(_frames_manifest(frame_count)) + "\n"


## Writes one tiny real JPEG so Image.load_from_file exercises the frame path.
func _write_frame(frames_dir: String, index: int) -> void:
	var image := Image.create(4, 4, false, Image.FORMAT_RGB8)
	image.fill(Color(0.1 * float(index % 7), 0.2, 0.3))
	image.save_jpg(frames_dir.path_join("%05d.jpg" % index))


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists("JCGameBridge"):
		return null
	return ClassDB.instantiate("JCGameBridge") as RefCounted


func _layer() -> Node:
	return JCMovieLayer.new()


## W14.25: converted movies present in the untracked build/import/video cache,
## shortest first so the probe stays bounded. Empty when nothing was converted
## on this checkout (the probe then skips with a labelled reason).
func _converted_frames_movies() -> Array:
	var project_root: String = ProjectSettings.globalize_path("res://").path_join("..").simplify_path()
	var video_root: String = project_root.path_join("build").path_join("import").path_join("video")
	var movies: Array = []
	var dir := DirAccess.open(video_root)
	if dir == null:
		return movies
	dir.list_dir_begin()
	var name: String = dir.get_next()
	while not name.is_empty():
		var directory: String = video_root.path_join(name)
		var metadata_path: String = directory.path_join("metadata.json")
		if dir.current_is_dir() and FileAccess.file_exists(metadata_path):
			var text: String = FileAccess.get_file_as_string(metadata_path)
			var parsed: Variant = JSON.parse_string(text)
			if parsed is Dictionary:
				var metadata: Dictionary = parsed
				var pattern: String = String(metadata.get("video_output_name", ""))
				if String(metadata.get("backend", "")) == "frames" \
						and pattern.contains("%05d") \
						and FileAccess.file_exists(directory.path_join(pattern % 0)):
					movies.append({"directory": directory, "metadata": metadata, "text": text})
		name = dir.get_next()
	dir.list_dir_end()
	movies.sort_custom(func(a: Dictionary, b: Dictionary) -> bool:
		var a_count: int = int((a["metadata"] as Dictionary).get("frame_count", 0))
		var b_count: int = int((b["metadata"] as Dictionary).get("frame_count", 0))
		if a_count != b_count:
			return a_count < b_count
		return String(a["directory"]) < String(b["directory"]))
	return movies


## Minimal PCM wave fixture (16-bit little-endian), so the per-track audio
## path is exercised with a real AudioStreamWAV and no corpus.
func _wav_bytes(rate: int = 48000, channels: int = 2, frames: int = 16) -> PackedByteArray:
	var data := PackedByteArray()
	data.resize(frames * channels * 2)
	for index: int in range(data.size()):
		data[index] = (index * 7) & 0xFF
	var bytes := PackedByteArray()
	bytes.append_array("RIFF".to_ascii_buffer())
	_put_u32(bytes, 36 + data.size())
	bytes.append_array("WAVE".to_ascii_buffer())
	bytes.append_array("fmt ".to_ascii_buffer())
	_put_u32(bytes, 16)
	_put_u16(bytes, 1) # PCM
	_put_u16(bytes, channels)
	_put_u32(bytes, rate)
	_put_u32(bytes, rate * channels * 2)
	_put_u16(bytes, channels * 2)
	_put_u16(bytes, 16)
	bytes.append_array("data".to_ascii_buffer())
	_put_u32(bytes, data.size())
	bytes.append_array(data)
	return bytes


func test_manifest_mirror_and_timing_helpers() -> void:
	# Without the native seam the GDScript schema mirror validates and the
	# documented timing formulas are used (same values as fmv_manifest.hpp).
	var layer := _layer()
	var registered: Dictionary = layer.register_movie_from_manifest("M01Intro", _manifest_text())
	expect_eq(registered.get("disposition", ""), "ok", "synthetic manifest registers")
	expect_eq(int((registered.get("manifest", {}) as Dictionary).get("frame_count", 0)), 247,
			"frame count from the manifest")
	layer.start("M01Intro")
	expect_eq(layer.frame_count, 247, "the started movie keeps the frame count")
	expect_eq(layer.mission_steps(), 989, "247 frames @29.97 = 989 mission steps")
	expect_eq(layer.mission_steps_for_duration(82.416), 9890, "M01Intro span")
	expect_eq(layer.mission_steps_for_duration(52.152), 6258, "M01Outro span")
	expect_eq(layer.mission_steps_for_duration(-1.0), 0, "negative duration clamps to 0")
	expect_true(absf(layer.frame_due_wall_time(30) - 30.0 * 100.0 / 2997.0) < 0.0001,
			"frame 30 is due at 30/fps")
	layer.free()


func test_native_seam_matches_the_mirror() -> void:
	# The C++ seam is authoritative when the extension is loaded: the same
	# manifest parses to the same timing with the canonical hash filled in.
	var bridge := _bridge_or_skip()
	if bridge == null:
		return # extension not loaded: covered by the mirror test
	var layer := _layer()
	layer.set_timing_source(bridge)
	var registered: Dictionary = layer.register_movie_from_manifest("M01Intro", _manifest_text())
	expect_eq(registered.get("disposition", ""), "ok", "native manifest summary accepts it")
	var manifest: Dictionary = registered.get("manifest", {})
	expect_eq(int(manifest.get("frame_count", 0)), 247, "native summary frame count")
	expect_eq(int(manifest.get("mission_steps", 0)), 989, "native summary mission steps")
	expect_ne(int(manifest.get("canonical_hash", 0)), 0, "native summary carries the hash")
	layer.start("M01Intro")
	expect_true(absf(layer.frame_due_wall_time(123) - 123.0 * 100.0 / 2997.0) < 0.0001,
			"native due time matches the formula")
	var rejected: Dictionary = layer.register_movie_from_manifest("bad", "{}")
	expect_eq(rejected.get("disposition", ""), "error", "invalid metadata is rejected")
	layer.free()


func test_fixed_tick_advance_finishes_naturally() -> void:
	var layer := _layer()
	layer.register_movie_from_manifest("M01Intro", _manifest_text())
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	var started: Dictionary = layer.start("M01Intro", 0.0)
	expect_eq(started.get("disposition", ""), "ok", "registered movie starts")
	expect_true(layer.playing, "playing after start")
	# One second at 120 Hz = 120 fixed ticks; 29.97 fps -> frame 29 due.
	for _tick: int in range(120):
		layer.advance(1.0 / 120.0)
	expect_eq(layer.frames_decoded, 29, "frames decode from the fixed tick count")
	expect_true(layer.playing, "still playing after one second")
	layer.advance(10.0)
	expect_false(layer.playing, "past the duration the movie ends")
	expect_eq(layer.frames_decoded, 247, "the cursor latches at the frame count")
	expect_eq(finished.size(), 1, "one finish report")
	if finished.size() == 1:
		expect_eq(finished[0][0], "M01Intro", "the report names the movie")
		expect_false(finished[0][1], "a natural end is not a skip")
	# A finished movie never reports again.
	layer.advance(1.0)
	expect_eq(finished.size(), 1, "idempotent after finish")
	layer.free()


func test_skip_input_ends_the_movie() -> void:
	var layer := _layer()
	layer.register_movie_from_manifest("M01Intro", _manifest_text())
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	layer.start("M01Intro", 0.0)
	expect_false(layer.handle_input_action("jc_use", false), "release does not skip")
	expect_true(layer.handle_input_action("jc_use", true), "use skips the movie")
	expect_false(layer.playing, "skip ends playback")
	expect_eq(finished.size(), 1, "skip reports once")
	if finished.size() == 1:
		expect_true(finished[0][1], "the report is a skip")
	expect_false(layer.request_skip(), "a second skip is a no-op")
	expect_false(layer.handle_input_action("jc_jump", true), "nothing left to skip")
	layer.free()


func test_observe_command_state_start_and_silent_stop() -> void:
	var layer := _layer()
	layer.register_movie_from_manifest("M01Intro", _manifest_text())
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	# wall_start is a parameter: the mission tick time at the play request.
	var started: Dictionary = layer.observe_command_state(
			{"movie_playing": true, "movie_subject": "M01Intro"}, 12.5)
	expect_eq(started.get("action", ""), "started", "a play request starts the movie")
	expect_true(layer.playing, "playing after the play request")
	expect_true(absf(layer.wall_start - 12.5) < 0.0001, "wall_start stored verbatim")
	expect_true(absf(layer.frame_due_wall_time(1) - (12.5 + 100.0 / 2997.0)) < 0.0001,
			"due time is relative to the passed wall_start")
	# The VM stops the movie: the layer stops silently, never feeding a token.
	var stopped: Dictionary = layer.observe_command_state(
			{"movie_playing": false, "movie_subject": "M01Intro"}, 13.0)
	expect_eq(stopped.get("action", ""), "stopped", "the stop edge stops playback")
	expect_false(layer.playing, "not playing after the VM stop")
	expect_eq(finished.size(), 0, "no finish report for a VM-owned stop")
	layer.free()


func test_missing_content_reports_once() -> void:
	var layer := _layer()
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	var play := {"movie_playing": true, "movie_subject": "M01Intro"}
	var missing: Dictionary = layer.observe_command_state(play, 0.0)
	expect_eq(missing.get("action", ""), "missing", "unregistered content is labelled")
	expect_true(layer.content_state.begins_with("missing:"), "content state names the gap")
	expect_eq(finished.size(), 1, "the missing movie is reported once")
	if finished.size() == 1:
		expect_true(finished[0][1], "missing content is reported as a skip")
	# The same stale snapshot does not report again.
	layer.observe_command_state(play, 0.0)
	expect_eq(finished.size(), 1, "no repeated report from stale state")
	# Once the VM stops it, a later play reports again.
	layer.observe_command_state({"movie_playing": false, "movie_subject": "M01Intro"}, 0.0)
	layer.observe_command_state(play, 0.0)
	expect_eq(finished.size(), 2, "a new play request reports again")
	layer.free()


## W14.9: three queued movies, one replaced before it presents a frame.
func test_queue_drop_counts_a_replaced_movie_before_its_first_frame() -> void:
	var layer := _layer()
	for movie_name: String in ["M01", "M02", "M03"]:
		layer.register_movie_from_manifest(movie_name, _manifest_text())
	layer.observe_command_state({"movie_playing": true, "movie_subject": "M01"}, 0.0)
	expect_eq(layer.movie_drops, 0, "the first queued movie is not a drop")
	# M01 is replaced by M02 before decoding anything: one drop.
	layer.observe_command_state({"movie_playing": true, "movie_subject": "M02"}, 0.1)
	expect_eq(layer.movie_drops, 1, "a movie replaced before its first frame is a drop")
	for _tick: int in range(5):
		layer.advance(1.0 / 120.0)
	expect_eq(layer.frames_decoded, 1, "M02 presents its first frame")
	# M02 already presented a frame, so M03 replacing it is not a drop.
	layer.observe_command_state({"movie_playing": true, "movie_subject": "M03"}, 0.2)
	expect_eq(layer.movie_drops, 1, "a replacement after the first frame is not a drop")
	expect_eq(layer.state_report().get("movie_drops", -1), 1, "the report carries the count")
	layer.free()


## W14.9: a skip before the first frame is a drop; after it is not.
func test_queue_drop_counts_a_skip_before_the_first_frame() -> void:
	var layer := _layer()
	layer.register_movie_from_manifest("M01", _manifest_text())
	layer.start("M01", 0.0)
	expect_true(layer.request_skip(), "skip before the first frame ends the movie")
	expect_eq(layer.movie_drops, 1, "a skip before the first frame is a drop")
	layer.start("M01", 0.0)
	for _tick: int in range(5):
		layer.advance(1.0 / 120.0)
	expect_true(layer.request_skip(), "skip after the first frame ends the movie")
	expect_eq(layer.movie_drops, 1, "a skip after the first frame is not a drop")
	layer.free()


func test_audio_tracks_load_as_audio_stream_wav() -> void:
	var directory: String = create_temp_dir("movie_audio")
	if directory.is_empty():
		return
	var wav_path: String = write_fixture_file(directory, "audio-1.wav", _wav_bytes())
	expect_not_empty(wav_path, "wav fixture written")
	var layer := _layer()
	var registered: Dictionary = layer.register_movie_from_manifest("M01Intro", _manifest_text(),
			"", directory)
	expect_eq(registered.get("disposition", ""), "ok", "manifest with audio registers")
	layer.start("M01Intro", 0.0)
	expect_eq(layer.audio_state.size(), 1, "one per-track player state")
	if layer.audio_state.size() == 1:
		var track: Dictionary = layer.audio_state[0]
		expect_eq(track.get("state", ""), "loaded", "the wav loads outside the tree")
		expect_true(track.get("stream") is AudioStreamWAV, "the stream is an AudioStreamWAV")
	layer.free()
	remove_tree(directory)


func test_video_stream_unsupported_is_labelled() -> void:
	var layer := _layer()
	layer.register_movie_from_manifest("M01Intro", _manifest_text())
	# The conversion driver writes VP8 webm; Godot 4.4 ships Theora only.
	layer.movies["M01Intro"]["video_path"] = "movie.webm"
	layer.start("M01Intro", 0.0)
	expect_true(layer.video_state.contains("no VideoStream decoder"),
			"webm is a labelled unsupported video stream")
	expect_true(layer.playing, "timing and audio still run without a video decoder")
	layer.free()


func test_no_content_is_headless_safe() -> void:
	var layer := _layer()
	var started: Dictionary = layer.start("absent", 0.0)
	expect_eq(started.get("disposition", ""), "missing", "no content is a labelled miss")
	layer.advance(1.0) # never crashes without a playing movie
	expect_false(layer.playing, "nothing plays")
	var report: Dictionary = layer.state_report()
	expect_true(String(report.get("content_state", "")).begins_with("missing:"),
			"the report names the missing content")
	expect_eq(report.get("mission_steps", -1), 0, "no manifest -> no steps")
	layer.free()


func test_decode_never_advances_mission_state() -> void:
	# The invariant: the layer only calls the four pure FMV helpers. A spy
	# that also counts mission-mutating calls proves none happen across a
	# whole lifecycle (start, decode, natural end, replay, skip).
	var layer := _layer()
	var spy := SpyTiming.new()
	spy.summary = {
		"frame_count": 247, "fps_num": FPS_NUM, "fps_den": FPS_DEN,
		"duration_seconds": 247.0 * 100.0 / 2997.0,
		"video_output_name": "video.webm",
		"audio_tracks": [],
	}
	layer.set_timing_source(spy)
	layer.register_movie_from_manifest("M01Intro", "{}")
	layer.observe_command_state({"movie_playing": true, "movie_subject": "M01Intro"}, 0.0)
	for _tick: int in range(30):
		layer.advance(1.0 / 120.0)
	layer.request_skip()
	layer.observe_command_state({"movie_playing": true, "movie_subject": "M01Intro"}, 1.0)
	layer.advance(20.0)
	expect_true(spy.mutating_calls.is_empty(),
			"no process_token/movie_finish call: %s" % str(spy.mutating_calls))
	expect_true(spy.pure_calls.has("fmv_decode_next"), "the pure cursor helper drives decoding")
	expect_false(layer.has_method("process_token"), "the layer exposes no mission token path")
	expect_false(layer.has_method("movie_finish"), "the layer exposes no finish-token path")
	layer.free()


## W14.24: the codec-free frame backend maps the tick clock to a frame index,
## presents ImageTextures from a bounded window and never exceeds N resident
## frames.
func test_frame_backend_maps_the_tick_clock_and_bounds_the_window() -> void:
	var directory: String = create_temp_dir("movie_frames")
	if directory.is_empty():
		return
	var frames_dir: String = directory.path_join("frames")
	DirAccess.make_dir_recursive_absolute(frames_dir)
	for index: int in range(60):
		_write_frame(frames_dir, index)
	var layer := _layer()
	layer.frame_window_size = 4
	var pattern: String = frames_dir.path_join("%05d.jpg")
	var registered: Dictionary = layer.register_movie_from_manifest("M01Intro",
			_frames_manifest_text(60), pattern, directory)
	expect_eq(registered.get("disposition", ""), "ok", "frames manifest registers")
	expect_eq(String((registered.get("manifest", {}) as Dictionary).get("backend", "")),
			"frames", "the backend is carried into the entry")
	layer.start("M01Intro", 0.0)
	expect_true(layer.video_state.begins_with("frames:"), "the frame backend starts: %s"
			% layer.video_state)
	expect_eq(int(layer.frame_window_report().get("loaded", -1)), 4,
			"the preloaded window holds N frames")
	expect_true(layer._frame_view.texture is ImageTexture, "frame 0 is presented")
	var previous: int = -1
	for tick: int in range(1, 240):
		layer.advance(1.0 / 120.0)
		var index: int = layer.frame_index_for_elapsed(float(tick) / 120.0)
		expect_true(index >= previous, "tick -> frame mapping is monotonic")
		previous = index
		var window: Dictionary = layer.frame_window_report()
		expect_true(int(window.get("loaded", 99)) <= 4, "the window never exceeds N frames")
		var first: int = int(window.get("first", -1))
		var current: int = int(window.get("current", -1))
		expect_true(current >= first and current < first + 4,
				"the presented frame stays inside the window")
	expect_eq(layer.frame_index_for_elapsed(1.0e9), 59, "the mapping clamps to the last frame")
	expect_eq(layer.frame_index_for_elapsed(-5.0), 0, "negative time clamps to frame 0")
	expect_eq(layer.frame_index_for_elapsed(NAN), 0, "a non-finite time maps to frame 0")
	layer.free()
	remove_tree(directory)


## W14.24: a frames manifest carries exactly one hash per frame; the mirror and
## the native seam agree on the count.
func test_frames_manifest_hashes_match_the_frame_count() -> void:
	var layer := _layer()
	var bad: Dictionary = _frames_manifest(12)
	(bad["frame_hashes"] as Array).pop_back()
	var rejected: Dictionary = layer.register_movie_from_manifest("bad",
			JSON.stringify(bad) + "\n")
	expect_eq(rejected.get("disposition", ""), "error", "one hash per frame is required")
	var registered: Dictionary = layer.register_movie_from_manifest("M01Intro",
			_frames_manifest_text(12))
	var manifest: Dictionary = registered.get("manifest", {})
	expect_eq((manifest.get("frame_hashes", []) as Array).size(), 12,
			"the mirror keeps every per-frame hash")
	var bridge := _bridge_or_skip()
	if bridge != null:
		layer.set_timing_source(bridge)
		var native: Dictionary = layer.register_movie_from_manifest("M01Native",
				_frames_manifest_text(12))
		expect_eq(native.get("disposition", ""), "ok", "the native seam accepts a frames manifest")
		var native_manifest: Dictionary = native.get("manifest", {})
		expect_eq(String(native_manifest.get("backend", "")), "frames",
				"the native summary carries the backend")
		expect_eq((native_manifest.get("frame_hashes", []) as Array).size(), 12,
				"the native summary carries every frame hash")
		expect_ne(int(native_manifest.get("canonical_hash", 0)), 0,
				"frame hashes enter the canonical manifest hash")
	layer.free()


## W14.24: skip input on the frame backend ends the movie through the existing
## movie_finished report; wall_start stays the tick-derived parameter.
func test_frames_backend_skip_reports_through_movie_finished() -> void:
	var directory: String = create_temp_dir("movie_frames_skip")
	if directory.is_empty():
		return
	var frames_dir: String = directory.path_join("frames")
	DirAccess.make_dir_recursive_absolute(frames_dir)
	for index: int in range(8):
		_write_frame(frames_dir, index)
	var layer := _layer()
	layer.frame_window_size = 3
	layer.register_movie_from_manifest("M01Intro", _frames_manifest_text(8),
			frames_dir.path_join("%05d.jpg"), directory)
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	layer.start("M01Intro", 12.5)
	expect_true(absf(layer.wall_start - 12.5) < 0.0001,
			"wall_start is still the passed mission tick time")
	# The native timing helpers receive that parameter unchanged: the layer
	# never reads a clock, and the pure cursor still drives the decode.
	var spy := SpyTiming.new()
	layer.set_timing_source(spy)
	layer.frame_due_wall_time(7)
	expect_eq(spy.frame_due_args.size(), 4, "the due-time helper was called")
	if spy.frame_due_args.size() == 4:
		expect_eq(int(spy.frame_due_args[0]), 7, "frame reaches the helper")
		expect_eq(int(spy.frame_due_args[1]), FPS_NUM, "fps numerator reaches the helper")
		expect_eq(int(spy.frame_due_args[2]), FPS_DEN, "fps denominator reaches the helper")
		expect_true(absf(float(spy.frame_due_args[3]) - 12.5) < 0.0001,
				"wall_start reaches the helper as the tick-derived parameter")
	layer.advance(0.1)
	expect_true(layer.handle_input_action("jc_use", true), "skip input is consumed")
	expect_false(layer.playing, "skip ends the frame movie")
	expect_eq(finished.size(), 1, "skip reports once")
	if finished.size() == 1:
		expect_eq(finished[0][0], "M01Intro", "the report names the movie")
		expect_true(finished[0][1], "the report is a skip")
	expect_eq(layer.frame_window_report().get("loaded", -1), 0,
			"the window is released on skip")
	expect_true(spy.mutating_calls.is_empty(),
			"the layer never calls movie_finish itself: %s" % str(spy.mutating_calls))
	layer.free()
	remove_tree(directory)


## W14.24: a missing frame file is a labelled state; timing keeps running.
func test_frames_backend_missing_frame_is_labelled() -> void:
	var directory: String = create_temp_dir("movie_frames_missing")
	if directory.is_empty():
		return
	var layer := _layer()
	layer.register_movie_from_manifest("M01Intro", _frames_manifest_text(60),
			directory.path_join("frames").path_join("%05d.jpg"), directory)
	layer.start("M01Intro", 0.0)
	expect_true(layer.video_state.contains("missing"),
			"a missing JPEG is reported, never fabricated: %s" % layer.video_state)
	layer.advance(1.0) # never crashes without frame files
	expect_true(layer.playing, "timing keeps running without frame files")
	layer.free()
	remove_tree(directory)


## W14.25: headless playback probe over the converted external movie assets
## (untracked build/import/video). Skips, labelled, when no frames-backend
## conversion exists on this checkout. Asserts the real manifest parses, the
## tick -> frame mapping is monotonic and clamped, every audio track loads as
## an AudioStreamWAV, and the layer reports playing then finished without a
## mission mutation. Visual correctness ("it looks right") stays user-run.
func test_converted_movie_playback_probe() -> void:
	var movies: Array = _converted_frames_movies()
	if movies.is_empty():
		print("[SKIP] movie playback probe: no converted frames-backend movie "
				+ "under build/import/video (run tools/convert_fmv.py --frames)")
		return
	var candidate: Dictionary = movies[0] # shortest converted movie
	var metadata: Dictionary = candidate["metadata"]
	var directory: String = candidate["directory"]
	var frame_count: int = int(metadata.get("frame_count", 0))
	var fps_num: int = int(metadata.get("fps_num", 0))
	var fps_den: int = int(metadata.get("fps_den", 0))
	var duration: float = float(metadata.get("duration_seconds", 0.0))
	var tracks: Array = metadata.get("audio_tracks", [])
	expect_true(frame_count > 0, "the converted manifest has frames")
	expect_true(fps_num > 0 and fps_den > 0, "the converted manifest has a frame rate")
	expect_true(duration > 0.0, "the converted manifest has a duration")
	expect_eq(String(metadata.get("backend", "")), "frames",
			"the converted manifest is the frame backend")
	expect_eq((metadata.get("frame_hashes", []) as Array).size(), frame_count,
			"one frame hash per converted frame")
	expect_true(tracks.size() > 0, "the converted manifest has audio tracks")

	# The layer parses the real metadata.json through its schema mirror.
	var layer := _layer()
	layer.frame_window_size = 3
	var pattern_path: String = directory.path_join(String(metadata.get("video_output_name", "")))
	var registered: Dictionary = layer.register_movie_from_manifest("converted",
			candidate["text"], pattern_path, directory)
	expect_eq(registered.get("disposition", ""), "ok", "the converted manifest registers")
	var mirrored: Dictionary = registered.get("manifest", {})
	expect_eq(String(mirrored.get("backend", "")), "frames",
			"the mirror keeps the frames backend")
	expect_eq((mirrored.get("frame_hashes", []) as Array).size(), frame_count,
			"the mirror keeps every frame hash")
	var frames_dir: String = pattern_path.get_base_dir()
	expect_eq(list_file_names(frames_dir).size(), frame_count,
			"the frame files on disk match the manifest count")
	expect_true(FileAccess.file_exists(pattern_path % 0), "frame 0 exists on disk")
	expect_true(FileAccess.file_exists(pattern_path % (frame_count - 1)),
			"the last frame exists on disk")

	# Tick -> frame mapping: floor(elapsed * fps), monotonic, clamped.
	var started: Dictionary = layer.start("converted", 0.0)
	expect_eq(started.get("disposition", ""), "ok", "the converted movie starts")
	expect_true(layer.playing, "the layer reports playing at start")
	expect_eq(layer.frame_count, frame_count, "the started movie keeps the frame count")
	var previous: int = -1
	var samples: Array[float] = [0.0, -1.0, 0.5 * float(fps_den) / float(fps_num), 1.0,
			duration * 0.25, duration * 0.5, duration - 0.001, duration,
			duration + 10.0, 1.0e9, NAN]
	for seconds: float in samples:
		var index: int = layer.frame_index_for_elapsed(seconds)
		expect_true(index >= 0 and index < frame_count,
				"the mapping stays inside the movie: %s -> %d" % [str(seconds), index])
		if is_finite(seconds) and seconds >= 0.0:
			expect_true(index >= previous, "the tick -> frame mapping is monotonic")
			previous = index
	expect_eq(layer.frame_index_for_elapsed(duration), frame_count - 1,
			"the mapping clamps at the last frame")
	expect_eq(layer.frame_index_for_elapsed(duration + 10.0), frame_count - 1,
			"past the end clamps to the last frame")
	expect_eq(layer.frame_index_for_elapsed(-1.0), 0, "negative time clamps to frame 0")

	# Every converted audio track loads as an AudioStreamWAV.
	expect_eq(layer.audio_state.size(), tracks.size(),
			"one audio state per converted track")
	for state: Variant in layer.audio_state:
		var track: Dictionary = state
		expect_eq(String(track.get("state", "")), "loaded",
				"audio track %s loads" % track.get("output_name"))
		expect_true(track.get("stream") is AudioStreamWAV,
				"audio track %s is an AudioStreamWAV" % track.get("output_name"))

	# Playing -> finished on the fixed tick, and the existing invariant holds:
	# the layer only calls pure helpers, never a mission-mutating method.
	var spy := SpyTiming.new()
	layer.set_timing_source(spy)
	var finished: Array = []
	layer.movie_finished.connect(func(subject: String, skipped: bool) -> void:
		finished.append([subject, skipped]))
	var ticks: int = int(ceil(duration * 120.0)) + 120
	var tick: int = 0
	while layer.playing and tick < ticks:
		layer.advance(1.0 / 120.0)
		tick += 1
	expect_false(layer.playing, "the converted movie finishes on its own clock")
	expect_eq(finished.size(), 1, "the finish is reported once")
	if finished.size() == 1:
		expect_eq(finished[0][0], "converted", "the finish names the movie")
		expect_false(finished[0][1], "the finish is natural, not a skip")
	expect_eq(layer.frames_decoded, frame_count, "every converted frame was decoded")
	expect_true(spy.mutating_calls.is_empty(),
			"no mission mutation during playback: %s" % str(spy.mutating_calls))
	expect_true(spy.pure_calls.has("fmv_decode_next"),
			"the pure cursor helper drives the probe")
	layer.free()
