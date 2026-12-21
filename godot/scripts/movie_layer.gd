extends Node

## W11.1 FMV playback layer (playability plan W11.1; docs/decoding-reference.md
## section 5.12).
##
## Contract:
##   Inputs: converted-movie manifests (metadata.json text registered per
##   movie subject), the snapshot command-state block
##   (command_state.movie_playing / movie_subject), a wall_start PARAMETER
##   (the mission tick time at which the movie started), fixed-tick deltas and
##   the skip input actions. Nothing else: no wall clock read, no mission VM
##   reference, no direct world mutation.
##   Outputs: the presented movie state (frames decoded, elapsed time, video /
##   per-track audio state) and two signals: movie_started(subject, manifest)
##   and movie_finished(subject, skipped). The finish signal is the ONLY way
##   this layer reports an end; the mission owner (game_root.gd -> the native
##   bridge -> MissionRuntime) feeds the authored stop/skip token back.
##   Errors: no path throws. A missing manifest, an unreadable stream or an
##   unsupported container becomes a labelled content/video/audio state and
##   the timing state machine keeps running or reports a labelled skip; a
##   movie with no registered content is reported once and never restarted
##   from the same stale snapshot.
##   Provenance: frame size/count, fps and audio tracks are decoded facts from
##   the converted manifest (fmv_manifest.hpp); the container/codec choice is
##   native tooling policy. The Godot 4.4 player decodes Theora (.ogv) only:
##   the conversion driver's VP8 webm is reported as an unsupported video
##   stream (labelled, never fabricated as played). Audio tracks are the
##   converted per-track wavs loaded as AudioStreamWAV (the W10 stream type).
##   Determinism: every timing read-out comes from the mission clock helpers
##   (jc_mission_steps_for_duration, jc_fmv_frame_due_wall_time,
##   jc_fmv_playback_decode_next) with wall_start passed in; the layer never
##   reads Time/OS ticks. Identical tick counts produce identical state.
##   INVARIANT ("decode never advances mission state"): this layer holds no
##   MissionRuntime/MissionClock and calls no mutating bridge method. Decoding
##   frames only updates its own presentation cursor; finishing only emits a
##   signal. The mission owner decides what to do with the report.
##   Headless-safe: plain Node/Control/player nodes, guarded resource loads; a
##   run without content or display keeps going.

## Emitted when a registered movie starts. `manifest` is the loaded summary.
signal movie_started(subject: String, manifest: Dictionary)
## Emitted when a movie ends naturally (`skipped` false) or through skip
## input (`skipped` true). The mission owner forwards this report; the layer
## never feeds the token itself.
signal movie_finished(subject: String, skipped: bool)

## Skip input actions (the documented use/jump keys, W0.4 input map).
const SKIP_ACTIONS: Array[String] = ["jc_use", "jc_jump"]

## Default audio bus for movie tracks: the Master mix (the W10 bus set is
## Master/SFX/Music/Dialogue; a movie carries one mixed multi-track stream
## per source track, not one bus per track).
const DEFAULT_AUDIO_BUS: String = "Master"

## Required metadata.json keys (schema version 1, fmv_manifest.hpp). The
## GDScript mirror below validates them only when the native seam is not
## available; JCGameBridge.fmv_manifest_summary is authoritative otherwise.
const MANIFEST_KEYS: Array[String] = [
	"schema_version",
	"source_path",
	"source_hash",
	"frame_width",
	"frame_height",
	"frame_count",
	"fps_num",
	"fps_den",
	"duration_seconds",
	"video_output_name",
	"video_size",
	"video_content_hash",
	"ffmpeg_version",
	"audio_tracks",
]

## The Godot 4.4 video decoders: VideoStreamTheora is the only shipped stream.
const VIDEO_EXTENSIONS: Array[String] = [".ogv", ".theora"]

## Optional pure-helper host: the native JCGameBridge. Only its documented
## pure methods are called (fmv_manifest_summary, fmv_mission_steps,
## fmv_frame_due_wall_time, fmv_decode_next) — never a mutating method.
var timing_source: Object = null

## Registered movies: subject -> {manifest, video_path, audio_paths, audio_bus}.
var movies: Dictionary = {}

## Presentation state of the current/last movie.
var playing: bool = false
var subject: String = ""
var manifest: Dictionary = {}
var wall_start: float = 0.0
var elapsed: float = 0.0
var frames_decoded: int = 0
var frame_count: int = 0
var fps_num: int = 0
var fps_den: int = 0
var content_state: String = "idle"
var video_state: String = "idle"
var audio_state: Array = []
var last_finish: Dictionary = {}

## Queue drops: queued movies that ended before decoding their first frame
## (replaced by a new subject, skipped by input, or requested but missing).
## Presentation-only instrumentation: a caller forwards it to the diagnostics
## counter; it is never part of the simulation canonical hash.
var movie_drops: int = 0

var _cursor_finished: bool = false
## The subject already reported to the mission owner while the snapshot still
## carries its play request (the report is synchronous; the snapshot updates
## on the next tick). Prevents restarting the same movie from stale state.
var _reported_subject: String = ""
var _video_player: VideoStreamPlayer = null
var _audio_players: Array[AudioStreamPlayer] = []


func _ready() -> void:
	set_process_unhandled_input(true)


## Binds the optional pure-helper host (the native game bridge). Pass null to
## fall back to the mirrored schema/timing formulas.
func set_timing_source(source: Object) -> void:
	timing_source = source


func clear_movies() -> void:
	movies.clear()
	_reported_subject = ""
	content_state = "idle"


## Registers one converted movie from its metadata.json path. Stream paths are
## derived from the manifest directory (video_output_name + every audio track
## output_name) so the manifest is the single layout source. Returns
## {disposition, subject, manifest, error}.
func register_movie(subject_name: String, manifest_path: String,
		audio_bus: String = DEFAULT_AUDIO_BUS) -> Dictionary:
	if subject_name.is_empty():
		return _manifest_error("", "empty movie subject")
	var file := FileAccess.open(manifest_path, FileAccess.READ)
	if file == null:
		return _manifest_error(subject_name,
				"cannot open manifest: %s (%s)" % [manifest_path,
						error_string(FileAccess.get_open_error())])
	var text: String = file.get_as_text()
	file.close()
	var parsed: Dictionary = _parse_manifest_text(text)
	if String(parsed.get("disposition", "")) != "ok":
		return parsed
	var loaded: Dictionary = parsed.get("manifest", {})
	var directory: String = manifest_path.get_base_dir()
	return _store_movie(subject_name, loaded,
			directory.path_join(String(loaded.get("video_output_name", ""))), directory, audio_bus)


## Registers one converted movie from manifest TEXT (tests / in-memory
## callers). `video_path` is the converted video file; `audio_dir` is the
## directory holding the audio-<track>.wav outputs (defaults to the video
## directory). Returns the register_movie shape.
func register_movie_from_manifest(subject_name: String, manifest_text: String,
		video_path: String = "", audio_dir: String = "",
		audio_bus: String = DEFAULT_AUDIO_BUS) -> Dictionary:
	if subject_name.is_empty():
		return _manifest_error("", "empty movie subject")
	var parsed: Dictionary = _parse_manifest_text(manifest_text)
	if String(parsed.get("disposition", "")) != "ok":
		return parsed
	var directory: String = audio_dir
	if directory.is_empty() and not video_path.is_empty():
		directory = video_path.get_base_dir()
	return _store_movie(subject_name, parsed.get("manifest", {}), video_path, directory, audio_bus)


func _store_movie(subject_name: String, loaded: Dictionary, video_path: String,
		audio_dir: String, audio_bus: String) -> Dictionary:
	var audio_paths: Dictionary = {}
	for track: Variant in loaded.get("audio_tracks", []):
		if track is Dictionary:
			var output_name: String = String((track as Dictionary).get("output_name", ""))
			if not output_name.is_empty() and not audio_dir.is_empty():
				audio_paths[output_name] = audio_dir.path_join(output_name)
	movies[subject_name] = {
		"manifest": loaded,
		"video_path": video_path,
		"audio_paths": audio_paths,
		"audio_bus": audio_bus,
	}
	return {"disposition": "ok", "subject": subject_name, "manifest": loaded, "error": {}}


## Parses + validates metadata.json text. Uses the native seam when a timing
## source is bound (authoritative), else a GDScript mirror of the documented
## schema (fields the layer consumes, no canonical hash). Returns
## {disposition, manifest, error}.
func _parse_manifest_text(text: String) -> Dictionary:
	if timing_source != null and timing_source.has_method("fmv_manifest_summary"):
		var summary: Dictionary = timing_source.fmv_manifest_summary(text)
		if String(summary.get("disposition", "")) == "ok":
			return {"disposition": "ok", "manifest": summary.get("manifest", {}), "error": {}}
		return {"disposition": "error", "manifest": {},
				"error": summary.get("error", {"reason": "manifest rejected"})}
	var parsed: Variant = JSON.parse_string(text)
	if not (parsed is Dictionary):
		return _manifest_error("", "metadata.json is not a JSON object")
	var source: Dictionary = parsed
	for key: String in MANIFEST_KEYS:
		if not source.has(key):
			return _manifest_error("", "metadata.json misses '%s'" % key)
	if int(source.get("schema_version", 0)) != 1:
		return _manifest_error("", "unsupported schema_version")
	for key: String in ["frame_width", "frame_height", "frame_count", "fps_num", "fps_den"]:
		if int(source.get(key, 0)) <= 0:
			return _manifest_error("", "%s must be positive" % key)
	var duration: float = float(source.get("duration_seconds", -1.0))
	if not is_finite(duration) or duration < 0.0:
		return _manifest_error("", "duration_seconds must be finite and non-negative")
	var tracks: Variant = source.get("audio_tracks", null)
	if not (tracks is Array):
		return _manifest_error("", "audio_tracks must be an array")
	var video_name: String = String(source.get("video_output_name", ""))
	if video_name.is_empty():
		return _manifest_error("", "video_output_name must not be empty")
	var previous_index: int = -1
	var seen: Dictionary = {}
	for track: Variant in tracks:
		if not (track is Dictionary):
			return _manifest_error("", "audio track is not an object")
		var row: Dictionary = track
		var source_index: int = int(row.get("source_index", -1))
		if source_index <= previous_index:
			return _manifest_error("", "audio_tracks source_index must be strictly ascending")
		previous_index = source_index
		var output_name: String = String(row.get("output_name", ""))
		if output_name.is_empty() or seen.has(output_name) or output_name == video_name:
			return _manifest_error("", "audio track output_name is empty, duplicate or the video")
		seen[output_name] = true
		if int(row.get("sample_rate", 0)) <= 0 or int(row.get("channels", 0)) <= 0:
			return _manifest_error("", "audio track sample_rate/channels must be positive")
	var mirrored: Dictionary = source.duplicate(true)
	mirrored["mission_steps"] = mission_steps_for_duration(duration)
	mirrored["canonical_hash"] = 0 # the native seam owns the canonical hash
	return {"disposition": "ok", "manifest": mirrored, "error": {}}


func _manifest_error(subject_name: String, reason: String) -> Dictionary:
	return {"disposition": "error", "subject": subject_name, "manifest": {},
			"error": {"reason": reason}}


## Mission steps a movie of `duration_seconds` spans. Native helper when the
## bridge is bound; the documented formula otherwise (round, ties away from
## zero; non-finite/negative -> 0).
func mission_steps_for_duration(duration_seconds: float) -> int:
	if timing_source != null and timing_source.has_method("fmv_mission_steps"):
		return int(timing_source.fmv_mission_steps(duration_seconds))
	if not is_finite(duration_seconds) or duration_seconds <= 0.0:
		return 0
	return int(floor(duration_seconds * 120.0 + 0.5))


## The mission steps of the loaded manifest.
func mission_steps() -> int:
	return mission_steps_for_duration(float(manifest.get("duration_seconds", 0.0)))


## Wall time at which `frame` is due. Native helper when bound; the documented
## formula otherwise (wall_start is always a parameter, never a clock read).
func frame_due_wall_time(frame: int) -> float:
	if timing_source != null and timing_source.has_method("fmv_frame_due_wall_time"):
		return float(timing_source.fmv_frame_due_wall_time(frame, fps_num, fps_den, wall_start))
	if fps_num <= 0 or fps_den <= 0:
		return wall_start
	return wall_start + float(frame) * float(fps_den) / float(fps_num)


## One presentation-cursor decode step. Native helper when bound; the
## documented cursor contract otherwise.
func _decode_next() -> Dictionary:
	if timing_source != null and timing_source.has_method("fmv_decode_next"):
		return timing_source.fmv_decode_next(frames_decoded, frame_count)
	var next: int = frames_decoded
	if next < frame_count:
		next += 1
	return {"frames_decoded": next, "finished": next >= frame_count}


## Starts the registered movie `subject_name`. `wall_start_seconds` is the
## mission tick time at movie start (a parameter; the layer never reads a
## clock). Returns {disposition, subject, frame_count, mission_steps} or a
## labelled missing/error shape.
func start(subject_name: String, wall_start_seconds: float = 0.0) -> Dictionary:
	if not movies.has(subject_name):
		content_state = "missing: no converted movie registered for '%s'" % subject_name
		return {"disposition": "missing", "subject": subject_name, "frame_count": 0,
				"mission_steps": 0}
	if playing and frames_decoded == 0:
		_note_queue_drop() # a direct start replaced the movie before its first frame
	_stop_playback()
	var entry: Dictionary = movies[subject_name]
	subject = subject_name
	manifest = entry.get("manifest", {})
	frame_count = int(manifest.get("frame_count", 0))
	fps_num = int(manifest.get("fps_num", 0))
	fps_den = int(manifest.get("fps_den", 0))
	wall_start = wall_start_seconds
	elapsed = 0.0
	frames_decoded = 0
	_cursor_finished = frame_count == 0
	playing = true
	content_state = "ok"
	_start_video(entry)
	_start_audio(entry)
	movie_started.emit(subject, manifest)
	return {"disposition": "ok", "subject": subject, "frame_count": frame_count,
			"mission_steps": mission_steps()}


## Advances the presentation by one fixed-tick delta (deterministic from the
## tick count). Decodes every frame the mission clock says is due, keeps the
## video position on the same clock and reports the natural end once.
func advance(delta_seconds: float) -> void:
	if not playing:
		return
	if is_finite(delta_seconds) and delta_seconds > 0.0:
		elapsed += delta_seconds
	if fps_num <= 0 or fps_den <= 0:
		_end(true, false) # a malformed manifest never fabricates a time
		return
	var due: int = int(floor(elapsed * float(fps_num) / float(fps_den)))
	var target: int = mini(due, frame_count)
	while frames_decoded < target and not _cursor_finished:
		var cursor: Dictionary = _decode_next()
		frames_decoded = int(cursor.get("frames_decoded", frames_decoded))
		_cursor_finished = bool(cursor.get("finished", false))
	if _cursor_finished:
		_end(true, false)
		return
	if _video_player != null and _video_player.stream != null:
		_video_player.stream_position = minf(elapsed, float(manifest.get("duration_seconds", 0.0)))


## Skip input: ends the movie early and reports it once. True when a movie was
## playing.
func request_skip() -> bool:
	return _end(true, true)


## Handles one input action edge. Only the documented skip actions end a movie;
## everything else is not consumed. Returns true when the action was consumed.
func handle_input_action(action: String, pressed: bool) -> bool:
	if not pressed or not playing:
		return false
	if SKIP_ACTIONS.has(action):
		return request_skip()
	return false


func _unhandled_input(event: InputEvent) -> void:
	for action: String in SKIP_ACTIONS:
		if event.is_action_pressed(action): # echo events are not "pressed"
			if handle_input_action(action, true) and get_viewport() != null:
				get_viewport().set_input_as_handled()
			return


## Applies one snapshot command-state block: a play request starts the
## registered movie, a stop (the VM already ended it) stops silently, and a
## play request for unregistered content is reported once as a labelled skip.
## `wall_start_seconds` is the mission tick time (parameter). Returns
## {action, subject} with action idle|started|missing|stopped.
func observe_command_state(command_state: Dictionary,
		wall_start_seconds: float = 0.0) -> Dictionary:
	var requested: bool = bool(command_state.get("movie_playing", false))
	var name: String = String(command_state.get("movie_subject", ""))
	var outcome: Dictionary = {"action": "idle", "subject": name}
	if not requested:
		_reported_subject = ""
		if playing:
			_end(false, false) # the VM ended it: never feed a token back
			outcome["action"] = "stopped"
		return outcome
	if name.is_empty():
		return outcome
	if playing:
		if subject == name:
			return outcome
		if frames_decoded == 0:
			_note_queue_drop() # replaced before its first frame
		_end(false, false) # a new subject replaced the old one
	if _reported_subject == name:
		return outcome # the report is in flight until the snapshot updates
	if not movies.has(name):
		_note_queue_drop() # queued content that never presented a frame
		content_state = "missing: no converted movie registered for '%s'" % name
		_reported_subject = name
		last_finish = {"subject": name, "skipped": true, "frames_decoded": 0,
				"elapsed": 0.0, "reported": true, "reason": "missing content"}
		movie_finished.emit(name, true)
		outcome["action"] = "missing"
		return outcome
	start(name, wall_start_seconds)
	outcome["action"] = "started"
	return outcome


## A diagnostics read-out (fixed field order). mission_steps comes from the
## loaded manifest; no field is invented.
func state_report() -> Dictionary:
	return {
		"subject": subject,
		"playing": playing,
		"content_state": content_state,
		"wall_start": wall_start,
		"elapsed": elapsed,
		"frames_decoded": frames_decoded,
		"frame_count": frame_count,
		"fps_num": fps_num,
		"fps_den": fps_den,
		"mission_steps": mission_steps(),
		"video_state": video_state,
		"audio": audio_state.duplicate(true),
		"movie_drops": movie_drops,
	}


## Counts one queued movie that ended before presenting a frame. Passive
## bookkeeping: never emits, never touches the mission or its clock.
func _note_queue_drop() -> void:
	movie_drops += 1


## Ends the current movie. `report` controls whether the owner is told (the
## finish signal); `skipped` says why. Returns true when a movie was playing.
func _end(report: bool, skipped: bool) -> bool:
	if not playing:
		return false
	if skipped and frames_decoded == 0:
		_note_queue_drop() # skipped before its first frame
	var finished_subject: String = subject
	last_finish = {"subject": finished_subject, "skipped": skipped,
			"frames_decoded": frames_decoded, "elapsed": elapsed, "reported": report}
	_stop_playback()
	if report:
		_reported_subject = finished_subject
		movie_finished.emit(finished_subject, skipped)
	return true


## Stops video/audio and clears the playing state. Never emits, never touches
## the mission.
func _stop_playback() -> void:
	playing = false
	subject = ""
	if _video_player != null:
		_video_player.stop()
		_video_player.stream = null
	var players: Array[AudioStreamPlayer] = _audio_players
	_audio_players = []
	for player: AudioStreamPlayer in players:
		if is_instance_valid(player):
			player.stop()
			player.stream = null
			if player.is_inside_tree():
				player.queue_free()
			else:
				player.free()


func _start_video(entry: Dictionary) -> void:
	video_state = "idle"
	var path: String = String(entry.get("video_path", ""))
	if path.is_empty():
		video_state = "skipped: no video path"
		return
	var extension: String = "." + path.get_extension().to_lower()
	if not VIDEO_EXTENSIONS.has(extension):
		video_state = "skipped: no VideoStream decoder for %s (Godot 4.4 ships Theora)" % extension
		return
	if not FileAccess.file_exists(path):
		video_state = "skipped: video file missing: %s" % path
		return
	if _video_player == null:
		_video_player = VideoStreamPlayer.new()
		_video_player.name = "MovieVideo"
		_video_player.expand = true
		_video_player.loop = false
		add_child(_video_player) # owned even outside the tree (tests)
	var stream := VideoStreamTheora.new()
	stream.file = path
	_video_player.stream = stream
	if is_inside_tree() and DisplayServer.get_name() != "headless":
		_video_player.play()
		video_state = "playing"
	else:
		video_state = "loaded (headless: not played)"


func _start_audio(entry: Dictionary) -> void:
	audio_state = []
	var paths: Dictionary = entry.get("audio_paths", {})
	var bus: String = String(entry.get("audio_bus", DEFAULT_AUDIO_BUS))
	for track: Variant in manifest.get("audio_tracks", []):
		if not (track is Dictionary):
			continue
		var row: Dictionary = track
		var output_name: String = String(row.get("output_name", ""))
		var state: Dictionary = {"output_name": output_name, "source_index":
				int(row.get("source_index", 0)), "state": "missing path", "stream": null}
		var path: String = String(paths.get(output_name, ""))
		if not path.is_empty() and FileAccess.file_exists(path):
			var stream: AudioStreamWAV = AudioStreamWAV.load_from_file(path)
			if stream != null:
				var player := AudioStreamPlayer.new()
				player.name = "MovieAudio%d" % int(row.get("source_index", 0))
				player.stream = stream
				player.bus = bus
				add_child(player) # owned even outside the tree (tests)
				if is_inside_tree():
					player.play()
					state["state"] = "playing"
				else:
					state["state"] = "loaded"
				state["stream"] = stream
				_audio_players.append(player)
			else:
				state["state"] = "unreadable wav: %s" % path
		audio_state.append(state)
	if audio_state.is_empty():
		audio_state.append({"output_name": "", "source_index": 0,
				"state": "no audio tracks", "stream": null})


func _exit_tree() -> void:
	# The node owns its players as children, so a tree exit only stops them;
	# the tree frees the nodes. (Regular _stop_playback still reclaims them.)
	if _video_player != null:
		_video_player.stop()
	for player: AudioStreamPlayer in _audio_players:
		if is_instance_valid(player):
			player.stop()
