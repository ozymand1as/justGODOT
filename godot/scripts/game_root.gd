extends Node

const JCAssetManifest = preload("res://scripts/asset_manifest.gd")
const JCDebugLog = preload("res://scripts/debug_log.gd")

## Composition root for the justGODOT runtime (implementation plan 3.3;
## playability plan W0.2/W0.3/W0.5).
##
## Contract:
##   Inputs: an optional installation root. Resolution order is the initialize()
##   argument, the installation_root export, then JC_GAME_ROOT.
##   Outputs: owns asset_manifest, debug_log, the scene-node references and —
##   when the native extension is loaded — one JCGameBridge wrapping the
##   deterministic JCGameSession (playability plan W0.2). Exposes the
##   deterministic integer tick and step_once(). _physics_process() drives
##   step_once() exactly once per physics tick at 120 Hz (W0.5).
##   Errors: a missing or invalid installation is logged as a warning and the
##   skeleton keeps running. Tests and CI never need original game files.
##   Provenance: services are created here and injected by reference. Nothing is
##   looked up through the scene tree, groups or autoload globals. The scene
##   nodes below are referenced (never created) when present; the tree in
##   main.tscn provides them (playability plan W0.3).
##
## W0.5 tick loop: step_once() advances the integer tick once and — while the
## game session runs in the "playing" flow state — drives exactly one bridge
## step with one quantized input frame. The rendering side reads last_snapshot
## (the phase-12 interpolation snapshot of the most recent step) and NEVER
## mutates simulation state from a render path. No wall clock enters the
## simulation: the tick is an integer, dt is diagnostics only.
##
## Replay (W0.5): replay_frames() reads a packed JCInputFrame file (8 bytes per
## frame, the JCGameBridge layout) into the step_input() Dictionary shape, so
## live input and replay share the same quantized frame stream.
##
## M0 holds only the manifest, the log and the fixed clock. Later milestones add
## WorldStreamer, MissionRuntime, PhysicsWorld, EntityRegistry and the rest as
## explicit members created in initialize().

## Fixed simulation rate from implementation plan 6.1.
const FIXED_TICKS_PER_SECOND: int = 120
const FIXED_DT: float = 1.0 / float(FIXED_TICKS_PER_SECOND)

@export var installation_root: String = ""

var asset_manifest: JCAssetManifest = null
var debug_log: JCDebugLog = null

## The native game bridge (JCGameBridge, playability plan W0.2): one heap
## JCGameSession + registered missions. Null when the extension is not loaded
## (the pure-GDScript skeleton keeps running; CI on an empty checkout never
## needs the binary).
var game_bridge: RefCounted = null

## Scene-node references resolved from main.tscn (playability plan W0.3).
## Null when the root is constructed without the scene (tests) — every
## consumer null-checks.
var world_3d: Node3D = null
var player_rig: Node3D = null
var camera: Camera3D = null
var hud_layer: CanvasLayer = null
var movie_layer: Node = null
var menu_layer: Node = null
var audio_node: Node = null
var music_player: AudioStreamPlayer = null
var sfx_player: AudioStreamPlayer = null
var dialogue_player: AudioStreamPlayer = null

## The phase-12 interpolation snapshot (Dictionary) of the most recent bridge
## step; empty until the first successful step. RENDERING READS THIS ONLY —
## simulation state is never mutated from it (W0.5).
var last_snapshot: Dictionary = {}

## Integer simulation tick. It only advances in step_once(), never in _process.
var tick: int = 0
## Last delta handed to step_once(). Diagnostics only; it never scales the tick.
var last_step_dt: float = 0.0
var initialized: bool = false


func _ready() -> void:
	initialize()


func _physics_process(delta: float) -> void:
	step_once(delta)


## Builds the M0 services plus the game bridge and the scene-node references.
## Safe to call again; it resets the tick to zero.
func initialize(root_path: String = "") -> void:
	debug_log = JCDebugLog.new()
	asset_manifest = JCAssetManifest.new()

	var resolved_root: String = root_path
	if resolved_root.is_empty():
		resolved_root = installation_root
	if resolved_root.is_empty():
		resolved_root = JCAssetManifest.game_root_from_environment()

	var manifest_valid: bool = asset_manifest.validate_at(resolved_root)
	if manifest_valid:
		debug_log.info("installation manifest ready: %s" % asset_manifest.describe())
	else:
		debug_log.warn("installation manifest unavailable: %s" % asset_manifest.describe())

	_check_physics_rate()

	_create_game_bridge(resolved_root)
	_resolve_scene_nodes()

	tick = 0
	last_step_dt = 0.0
	last_snapshot = {}
	initialized = true


## One fixed simulation step (exactly once per physics tick at 120 Hz, W0.5).
## Order per implementation plan 6.1 / playability plan W0.1, narrowed to the
## systems that exist:
##   1. consume one input frame            (bridge step; zero frame until the
##                                          W0.4 input bridge lands)
##   2..11. session phases                  (inside JCGameSession::step)
##  12. visual interpolation state          (last_snapshot; render reads only)
##
## The tick is an integer and dt is not accumulated, so identical call counts
## produce identical state on every host. The bridge step runs only while the
## session flow state is "playing" (flow gating, W0.6); before that the tick
## still advances (the M0 clock) but no simulation call is made.
func step_once(dt: float) -> void:
	if not initialized:
		initialize()
	tick += 1
	last_step_dt = dt
	if game_bridge != null and game_bridge.flow_state() == "playing":
		var result: Dictionary = game_bridge.step_input({})
		if result.get("disposition", "") == "ok":
			last_snapshot = result.get("snapshot", {})


## Reads a packed replay file (W0.5): 8 bytes per JCInputFrame, the
## JCGameBridge layout (actions u32 LE + four signed axis bytes). Returns the
## frames as an Array of step_input() Dictionaries, in file order. A missing
## file, a wrong-sized frame or an unloaded extension yields an empty Array
## (logged as a warning, never a crash).
func replay_frames(path: String) -> Array:
	var frames: Array = []
	if game_bridge == null or not game_bridge.has_method("unpack_input_frame"):
		if debug_log != null:
			debug_log.warn("replay reader unavailable (extension not loaded): %s" % path)
		return frames
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		if debug_log != null:
			debug_log.warn("replay file unreadable: %s" % path)
		return frames
	var bytes: PackedByteArray = file.get_buffer(file.get_length())
	file.close()
	var frame_size: int = 8 # JCGameBridge.kJCReplayFrameSize layout (bytes per frame)
	if bytes.size() % frame_size != 0:
		if debug_log != null:
			debug_log.warn("replay file size %d is not a multiple of %d: %s" % [bytes.size(), frame_size, path])
		return frames
	for offset: int in range(0, bytes.size(), frame_size):
		var unpacked: Dictionary = game_bridge.unpack_input_frame(bytes.slice(offset, offset + frame_size))
		if unpacked.get("disposition", "") != "ok":
			if debug_log != null:
				debug_log.warn("replay frame at %d rejected: %s" % [offset, str(unpacked.get("error", {}))])
			return []
		frames.append(unpacked.get("frame", {}))
	return frames


## Canonical diagnostics sample. M0 mixes only the tick; later systems append
## their own stable fields in step order.
func state_hash() -> int:
	return tick


func shutdown() -> void:
	tick = 0
	last_step_dt = 0.0
	last_snapshot = {}
	initialized = false
	game_bridge = null
	world_3d = null
	player_rig = null
	camera = null
	hud_layer = null
	movie_layer = null
	menu_layer = null
	audio_node = null
	music_player = null
	sfx_player = null
	dialogue_player = null
	asset_manifest = null
	debug_log = null


## Creates and boots the JCGameBridge when the native extension is loaded
## (playability plan W0.2). The session needs no assets, so boot succeeds
## without an installation; the resolved root is handed to boot() verbatim for
## the future W1.1 content services. Never logs an error on the healthy path.
func _create_game_bridge(resolved_root: String) -> void:
	game_bridge = null
	if not ClassDB.class_exists("JCGameBridge"):
		return
	var bridge := ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null:
		if debug_log != null:
			debug_log.warn("JCGameBridge instantiation failed; running without the session")
		return
	var result: Dictionary = bridge.boot(resolved_root)
	if result.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("JCGameBridge boot rejected: %s" % str(result.get("error", {})))
		return
	game_bridge = bridge
	if debug_log != null:
		debug_log.info("game bridge booted (flow: %s)" % bridge.flow_state())


## Resolves the main.tscn scene-node references (playability plan W0.3).
## Missing nodes stay null (a bare JCGameRoot.new() in tests has no children);
## nothing is created here — the scene owns the tree.
func _resolve_scene_nodes() -> void:
	world_3d = get_node_or_null(^"World3D") as Node3D
	player_rig = get_node_or_null(^"PlayerRig") as Node3D
	camera = get_node_or_null(^"PlayerRig/Camera") as Camera3D
	hud_layer = get_node_or_null(^"HudLayer") as CanvasLayer
	movie_layer = get_node_or_null(^"MovieLayer")
	menu_layer = get_node_or_null(^"MenuLayer")
	audio_node = get_node_or_null(^"Audio")
	if audio_node != null:
		music_player = audio_node.get_node_or_null(^"Music") as AudioStreamPlayer
		sfx_player = audio_node.get_node_or_null(^"Sfx") as AudioStreamPlayer
		dialogue_player = audio_node.get_node_or_null(^"Dialogue") as AudioStreamPlayer


func _check_physics_rate() -> void:
	var configured: int = int(ProjectSettings.get_setting("physics/common/physics_ticks_per_second", 0))
	if configured != FIXED_TICKS_PER_SECOND:
		debug_log.error(
			"physics/common/physics_ticks_per_second is %d, expected %d" % [configured, FIXED_TICKS_PER_SECOND]
		)
