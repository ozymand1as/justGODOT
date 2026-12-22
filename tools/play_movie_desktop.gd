extends SceneTree

## Desktop playback probe for the code-free FMV frame backend (W14.24).
##
## Usage (from the repository root; --script resolves against the godot
## project, so the tool path is ../tools/...):
##   /Applications/Godot_mono.app/Contents/MacOS/Godot --path godot \
##       --rendering-driver vulkan --script ../tools/play_movie_desktop.gd -- \
##       [--mission=A1M1] [--subject=a1m1_intro_sequence] [--ticks=600] \
##       [--video-root=DIR]
##
## It loads the real main scene, uses the production subject index
## (JCGameRoot.register_mission_movies -> build/import/video/mission_movies.json
## written by tools/convert_mission_fmv.py), drives the movie through the same
## snapshot command-state path as the game, and advances fixed ticks while the
## window presents frames. Then it sends the skip input and checks the existing
## movie_finished -> JCGameBridge.movie_finish forwarder (a spy replaces the
## bridge on the root only). Every check prints one [PROBE] line; exit 0 only
## when all pass. No wall clock: frame counts and fixed ticks only.

const MAIN_SCENE: String = "res://scenes/main.tscn"
const FIXED_DT: float = 1.0 / 120.0


## Records the root's finish forward without a native bridge/session.
class FinishSpy extends RefCounted:
	var calls: Array = []

	func movie_finish(skipped: bool) -> Dictionary:
		calls.append(skipped)
		return {"disposition": "ok"}

	func diagnostics_note(_counter: String, _delta: int) -> bool:
		return true


var _started: bool = false
var _failures: Array[String] = []
var _mission: String = "A1M1"
var _subject: String = "a1m1_intro_sequence"
var _ticks: int = 600
var _video_root: String = ""


func _initialize() -> void:
	for arg: String in OS.get_cmdline_user_args():
		if arg.begins_with("--mission="):
			_mission = arg.substr("--mission=".length())
		elif arg.begins_with("--subject="):
			_subject = arg.substr("--subject=".length())
		elif arg.begins_with("--ticks="):
			_ticks = maxi(1, arg.substr("--ticks=".length()).to_int())
		elif arg.begins_with("--video-root="):
			_video_root = arg.substr("--video-root=".length())


## SceneTree.root is not ready during _initialize(); the scene is added on the
## first main-loop iteration (the run_tests.gd pattern).
func _process(_delta: float) -> bool:
	if _started:
		return false
	_started = true
	_run()
	return false


func _check(condition: bool, message: String) -> void:
	if not condition:
		_failures.append(message)


func _finish() -> void:
	for failure: String in _failures:
		print("[PROBE] FAIL: %s" % failure)
	if _failures.is_empty():
		print("[PROBE] PASS")
		quit(0)
	else:
		quit(1)


func _run() -> void:
	var packed := load(MAIN_SCENE) as PackedScene
	if packed == null:
		print("[PROBE] FAIL: main scene %s missing" % MAIN_SCENE)
		quit(2)
		return
	var scene: Node = packed.instantiate()
	get_root().add_child(scene)
	var game_root: Node = scene
	# The probe drives the movie itself; the scene's own tick loop would
	# otherwise advance or stop it from an unrelated snapshot.
	game_root.set_process(false)
	game_root.set_physics_process(false)

	print("[PROBE] display=%s adapter=%s" % [DisplayServer.get_name(),
			RenderingServer.get_video_adapter_name()])
	var registration: Dictionary = game_root.call("register_mission_movies",
			_mission, _video_root)
	print("[PROBE] registration mission=%s disposition=%s registered=%s skipped=%s" % [
			_mission, str(registration.get("disposition", "")),
			str(registration.get("registered", [])), str(registration.get("skipped", []))])
	_check(String(registration.get("disposition", "")) == "ok",
			"the production subject index registered the mission movies")

	var movie: Variant = game_root.get("movie_control")
	_check(movie != null, "the movie layer exists after initialize")
	if movie == null:
		_finish()
		return
	var movies: Dictionary = movie.get("movies")
	_check(movies.has(_subject), "the index registered subject %s" % _subject)
	if not movies.has(_subject):
		_finish()
		return

	# The same tick-derived wall_start the game passes: 12.5 s at 120 Hz.
	var wall_start: float = 12.5
	game_root.set("tick", int(round(wall_start * 120.0)))
	game_root.set("last_snapshot", {
		"command_state": {"movie_playing": true, "movie_subject": _subject},
	})
	game_root.call("_drive_movie_layer")
	_check(bool(movie.get("playing")), "the snapshot command-state starts the movie")
	_check(absf(float(movie.get("wall_start")) - wall_start) < 0.0001,
			"wall_start is the tick-derived mission time")
	for index: int in range(_ticks):
		game_root.call("_drive_movie_layer")
		if index % 30 == 0:
			await process_frame

	var window: Dictionary = movie.call("frame_window_report")
	var frame_view: TextureRect = movie.get("_frame_view")
	var texture: Texture2D = frame_view.texture if frame_view != null else null
	var frames_decoded: int = int(movie.get("frames_decoded"))
	var frame_current: int = int(movie.get("_frame_current"))
	print("[PROBE] ticks=%d frames_decoded=%d frame_current=%d texture=%s window=%s video_state=%s audio_tracks=%d" % [
			_ticks, frames_decoded, frame_current,
			texture != null, str(window), str(movie.get("video_state")),
			(movie.get("audio_state") as Array).size()])
	_check(frames_decoded > 0, "the fixed tick decoded frames")
	_check(frame_current >= 0, "a frame index was presented")
	_check(texture != null, "the presenting TextureRect carries an ImageTexture")
	_check(frame_view != null and frame_view.is_inside_tree(),
			"the presenting TextureRect is in the presented scene tree")
	_check(int(window.get("loaded", 999)) <= int(window.get("size", 0)),
			"the resident texture window stays bounded")

	# Skip input ends the movie through the existing report: movie_finished ->
	# JCGameRoot._on_movie_finished -> JCGameBridge.movie_finish(skipped).
	var reported: Array = []
	movie.connect("movie_finished", func(subject: String, skipped: bool) -> void:
		reported.append([subject, skipped]))
	var spy := FinishSpy.new()
	game_root.set("game_bridge", spy)
	var consumed: bool = movie.call("handle_input_action", "jc_use", true)
	await process_frame
	print("[PROBE] skip consumed=%s playing=%s reported=%s movie_finish_calls=%s" % [
			consumed, bool(movie.get("playing")), str(reported), str(spy.calls)])
	_check(consumed, "the skip input is consumed")
	_check(not bool(movie.get("playing")), "skip ends the movie")
	_check(reported.size() == 1 and bool(reported[0][1]),
			"the layer reported one skipped finish")
	_check(spy.calls == [true],
			"the root forwarded the skip to the existing movie_finish path")
	_finish()
