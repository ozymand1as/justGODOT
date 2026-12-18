extends Node

const JCAssetManifest = preload("res://scripts/asset_manifest.gd")
const JCDebugLog = preload("res://scripts/debug_log.gd")
const JCInputBridge = preload("res://scripts/input_bridge.gd")
const JCCameraRig = preload("res://scripts/camera_rig.gd")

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
## step with one quantized input frame. The frame comes from the W0.4 live
## input bridge (input_bridge.gd: the jc_* InputMap actions + mouse motion,
## quantized by the bridge, never hand-packed here). Menu flow states send NO
## simulation input (W0.6: menus consume their own events via the bridge
## menu_action path). The rendering side reads last_snapshot (the phase-12
## interpolation snapshot of the most recent step) and NEVER mutates
## simulation state from a render path. No wall clock enters the simulation:
## the tick is an integer, dt is diagnostics only.
##
## Mouse capture (W0.4 frontend): Input.mouse_mode is CAPTURED while the
## session flow is "playing", VISIBLE otherwise; headless runs skip the write
## (the guard keeps CI green — mouse_mode has no headless meaning).
##
## Replay (W0.5/W4.1): replay_frames() reads a packed JCInputFrame file (8
## bytes per frame, the JCGameBridge layout) into the step_input() Dictionary
## shape, and run_replay_file() drives the whole file through the bridge's
## run_replay() in one call (no live input mixed in — the deterministic route
## bot's path). Live input and replay share the same quantized frame stream.
##
## M0 holds only the manifest, the log and the fixed clock. Later milestones add
## WorldStreamer, MissionRuntime, PhysicsWorld, EntityRegistry and the rest as
## explicit members created in initialize(). The W1.5 chunk streamer has landed
## as the JCStreamingBridge adapter (streaming_bridge): build_mission_world()
## attaches it under the mission world root and _process() drains its pending
## queue once per rendered frame (bounded batch); no-mission runs never attach
## it. MissionRuntime/PhysicsWorld/EntityRegistry wiring remains a later step.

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

## The live input bridge (W0.4): a JCInputBridge child node that turns the
## jc_* InputMap actions + mouse motion into one frame Dictionary per physics
## tick. Created in initialize(); null only when the root is shut down.
var input_bridge: Node = null

## The camera rig (W4.2): a JCCameraRig child node driving PlayerRig +
## Camera3D from the phase-12 snapshot once per RENDERED frame. Created in
## initialize(); null only when the root is shut down. Presentation only —
## it never mutates simulation state.
var camera_rig: Node = null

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

## The W1.3 terrain mesh instance attached under World3D when the bridge
## loaded the whole-island terrain (drawn u16 patch mesh from the opened
## content service). Null without an installation or without World3D — every
## consumer null-checks (the guarded path never fails a run).
var terrain_mesh_instance: MeshInstance3D = null

## The W1.4 mission world root ("MissionWorld" Node3D + its terrain patch)
## attached under World3D by build_mission_world() when a mission started.
## Null until a mission world built (or without the extension / an
## installation / a World3D node — every consumer null-checks). The previous
## mission world is freed before a new one is attached.
var mission_world_root: Node3D = null
## The full build_mission_world() Dictionary of the current mission world
## (mapping report, plan, scene_hash, spawn_points, terrain, skips, seams);
## empty until a mission world built.
var mission_world_report: Dictionary = {}

## The W1.5 chunk-streaming adapter (JCStreamingBridge) attached under the
## mission world root when a mission world built (guarded: null without the
## extension / an installation / a World3D node). _process() drains its
## pending queue once per rendered frame (bounded batch); the bridge owns the
## chunk nodes. No-mission runs never attach it (their behavior is unchanged).
var streaming_bridge: RefCounted = null
## The start_streaming() Dictionary of the current streaming stack
## (disposition/bridge/config/stats); empty until a mission world built.
var streaming_report: Dictionary = {}

## Integer simulation tick. It only advances in step_once(), never in _process.
var tick: int = 0
## Last delta handed to step_once(). Diagnostics only; it never scales the tick.
var last_step_dt: float = 0.0
var initialized: bool = false


func _ready() -> void:
	initialize()


func _physics_process(delta: float) -> void:
	step_once(delta)


## Presentation frame (W4.2 + W1.5): drives the camera rig once per RENDERED
## frame (not per simulation tick) from the last snapshot, then drains the
## chunk-streaming adapter's pending queue (one bounded batch per frame). The
## rig and the drain are presentation/main-thread only — they never mutate
## simulation state, and the render delta they receive never enters
## JCInputFrame or the canonical hash. The aim FOV variant mirrors the jc_aim
## input action (frontend wiring; headless reads it as not held).
func _process(delta: float) -> void:
	if camera_rig != null:
		camera_rig.aiming = Input.is_action_pressed("jc_aim")
		var flow: String = game_bridge.flow_state() if game_bridge != null else ""
		camera_rig.update_frame(last_snapshot, flow, delta)
	_streaming_frame()


## W1.5 streaming frame: feeds the player cell (the LOD distance-band input)
## from the last phase-12 snapshot and drains the adapter's pending queue (one
## bounded batch per rendered frame; the streamer's per-tick budgets bound
## event GENERATION, the adapter bounds the per-frame materialization). The
## player position is read from the snapshot (render reads it only — the
## simulation is never mutated here). Guarded: without a streaming bridge (no
## mission world built / no extension / no installation) this is a no-op.
func _streaming_frame() -> void:
	if streaming_bridge == null:
		return
	var snapshot_player: Dictionary = last_snapshot.get("player", {})
	var position: Variant = snapshot_player.get("position", null)
	if position is Array and position.size() == 3:
		streaming_bridge.set_player_cell(float(position[0]), float(position[2]))
	streaming_bridge.drain_pending()


## Builds the M0 services plus the game bridge and the scene-node references.
## Safe to call again; it resets the tick to zero.
func initialize(root_path: String = "") -> void:
	# W1.5: stop any streaming stack from a previous initialize() (the old
	# bridge detaches its streamer + frees its chunk nodes) before the new
	# services are created.
	_stop_streaming()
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
	_create_input_bridge()
	_resolve_scene_nodes()
	_create_camera_rig()
	_load_terrain()

	tick = 0
	last_step_dt = 0.0
	last_snapshot = {}
	initialized = true


## One fixed simulation step (exactly once per physics tick at 120 Hz, W0.5).
## Order per implementation plan 6.1 / playability plan W0.1, narrowed to the
## systems that exist:
##   1. consume one input frame            (the W0.4 live input bridge builds
##                                          the frame Dictionary; the bridge
##                                          quantizes it — never hand-packed)
##   2..11. session phases                  (inside JCGameSession::step)
##  12. visual interpolation state          (last_snapshot; render reads only)
##
## The tick is an integer and dt is not accumulated, so identical call counts
## produce identical state on every host. The bridge step runs only while the
## session flow state is "playing" (flow gating, W0.6); in menu flow states NO
## simulation input is sent (menus consume their own events via the bridge
## menu_action path, W0.6) — before Playing the tick still advances (the M0
## clock) but no simulation call is made. Mouse capture follows the flow state
## (CAPTURED while playing, VISIBLE otherwise; headless runs skip the write).
func step_once(dt: float) -> void:
	if not initialized:
		initialize()
	tick += 1
	last_step_dt = dt
	_update_mouse_capture()
	if game_bridge != null and game_bridge.flow_state() == "playing":
		var frame: Dictionary = {}
		if input_bridge != null:
			frame = input_bridge.sample_frame()
		var result: Dictionary = game_bridge.step_input_dict(frame)
		if result.get("disposition", "") == "ok":
			last_snapshot = result.get("snapshot", {})


## Mouse capture policy (W0.4 frontend): CAPTURED while the session flow is
## "playing", VISIBLE in every menu/flow state. Headless runs skip the write
## entirely (guard: mouse_mode has no headless meaning and the frontend is
## never under test there).
func _update_mouse_capture() -> void:
	if DisplayServer.get_name() == "headless":
		return
	if game_bridge == null:
		return
	var want: int = Input.MOUSE_MODE_VISIBLE
	if game_bridge.flow_state() == "playing":
		want = Input.MOUSE_MODE_CAPTURED
	if Input.mouse_mode != want:
		Input.mouse_mode = want


## Runs one packed replay file (W4.1) end to end through the bridge: reads the
## file bytes (8-byte JCInputFrame layout) and hands them to
## JCGameBridge.run_replay() — the session is stepped once per frame with NO
## live input mixed in (the deterministic route bot's exact path). Requires the
## session to be in the "playing" flow state (the bridge returns a structured
## error otherwise). A missing/unreadable file yields a structured error
## Dictionary, never a crash.
func run_replay_file(path: String) -> Dictionary:
	var failure := {"disposition": "error", "error": {"reason": "replay unavailable"}}
	if game_bridge == null:
		if debug_log != null:
			debug_log.warn("replay runner unavailable (extension not loaded): %s" % path)
		return failure
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		if debug_log != null:
			debug_log.warn("replay file unreadable: %s" % path)
		return failure
	var bytes: PackedByteArray = file.get_buffer(file.get_length())
	file.close()
	var result: Dictionary = game_bridge.run_replay(bytes)
	if result.get("disposition", "") != "ok" and debug_log != null:
		debug_log.warn("replay run rejected: %s" % str(result.get("error", {})))
	return result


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
	_free_mission_world()
	game_bridge = null
	if input_bridge != null:
		input_bridge.free()
	input_bridge = null
	if camera_rig != null:
		camera_rig.free()
	camera_rig = null
	if terrain_mesh_instance != null:
		terrain_mesh_instance.free()
	terrain_mesh_instance = null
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


## Creates the live input bridge child node (W0.4). Safe to call again (the
## previous bridge is freed first). The bridge is a plain Node: it accumulates
## mouse motion in _unhandled_input and builds the frame Dictionary on demand
## (step_once). It needs no extension and no installation.
func _create_input_bridge() -> void:
	if input_bridge != null:
		input_bridge.free()
	input_bridge = JCInputBridge.new()
	add_child(input_bridge)


## Creates the camera rig child node (W4.2). Safe to call again (the previous
## rig is freed first). The rig binds the scene-node references (null when
## the root was constructed without the scene — every rig path stays
## guarded) and the optional game bridge (null without the extension: the
## rig falls back to its mirrored constants). It needs no extension and no
## installation.
func _create_camera_rig() -> void:
	if camera_rig != null:
		camera_rig.free()
	camera_rig = JCCameraRig.new()
	add_child(camera_rig)
	camera_rig.bind(player_rig, camera, world_3d, game_bridge)


## Loads the W1.3 whole-island terrain through the bridge and attaches the
## drawn mesh under World3D when present. Guarded on every path so a run
## without the extension, without an installation or without a World3D node
## keeps going (never an error): the bridge returns a structured Dictionary
## and this only attaches the mesh on the "ok" disposition. The mission-rect
## path (load_terrain_for_rect) is wired on the bridge but not driven here —
## W1.4 mission scene assembly supplies the terrain rect from the mapping
## report. No wall clock, no fabricated content.
func _load_terrain() -> void:
	terrain_mesh_instance = null
	if game_bridge == null:
		return
	if not game_bridge.has_method("load_terrain_global"):
		return
	if not game_bridge.content_ready():
		if debug_log != null:
			debug_log.info("terrain skipped: no installation content")
		return
	var result: Dictionary = game_bridge.load_terrain_global()
	if result.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("terrain load rejected: %s" % str(result.get("error", {})))
		return
	var mesh: Mesh = result.get("mesh") as Mesh
	if mesh == null:
		if debug_log != null:
			debug_log.info("terrain plan built; no drawn mesh (non-square or absent)")
		return
	if world_3d == null:
		if debug_log != null:
			debug_log.info("terrain mesh ready; no World3D node to attach")
		return
	terrain_mesh_instance = MeshInstance3D.new()
	terrain_mesh_instance.name = "TerrainPatch"
	terrain_mesh_instance.mesh = mesh
	world_3d.add_child(terrain_mesh_instance)
	if debug_log != null:
		var plan: Dictionary = result.get("plan", {})
		debug_log.info("terrain attached under World3D (hash %s, water %s)" % [
			str(plan.get("canonical_hash", 0)), str(plan.get("water_level", 0.0))
		])


## Builds the W1.4 mission world for one registered mission and attaches the
## root under World3D. Guarded on every path: without the extension, without
## an installation or without a World3D node the bridge returns a structured
## Dictionary and this only attaches the root on the "ok" disposition (a
## failure never crashes the shell — it is reported and the run continues).
## The previous mission world (if any) is freed first. The mission must be
## registered + started on the bridge (begin_mission does both); this method
## only assembles the world. No wall clock, no fabricated content.
func build_mission_world(mission_id: String) -> Dictionary:
	var failure := {"disposition": "error", "error": {"reason": "mission world unavailable"}}
	if game_bridge == null:
		if debug_log != null:
			debug_log.warn("mission world skipped: bridge unavailable (mission %s)" % mission_id)
		return failure
	if not game_bridge.has_method("build_mission_world"):
		if debug_log != null:
			debug_log.warn("mission world skipped: bridge lacks build_mission_world")
		return failure
	var result: Dictionary = game_bridge.build_mission_world(mission_id)
	if result.get("disposition", "") == "error" and debug_log != null:
		debug_log.warn("mission world rejected: %s" % str(result.get("error", {})))
	_free_mission_world()
	if result.get("disposition", "") != "ok":
		# "skipped" (no scene) and "error" both keep the shell running; the
		# report is kept for diagnostics either way.
		mission_world_report = result
		return result
	var root: Node3D = result.get("root") as Node3D
	if root == null:
		if debug_log != null:
			debug_log.warn("mission world ok but no root to attach")
		mission_world_report = result
		return result
	mission_world_root = root
	mission_world_report = result
	if world_3d != null:
		world_3d.add_child(root)
	else:
		# No World3D node (tests): the root stays unparented and this object
		# owns it (shutdown frees it).
		add_child(root)
	if debug_log != null:
		var spawn_points: Dictionary = result.get("spawn_points", {})
		debug_log.info(
			"mission world attached (scene %s, hash %s, spawns %s)" % [
				str((result.get("mapping_report", {}) as Dictionary).get("scene", "")),
				str(result.get("scene_hash", 0)),
				str(spawn_points.get("total", 0)),
			]
		)
	# W1.5: the streaming stack is mission-scoped — it is created/attached
	# here (the chunk nodes ride under the mission world root), never on
	# no-mission runs. Guarded: without the extension/content the bridge
	# returns a structured Dictionary and the run keeps going.
	_start_streaming(root)
	return result


## Starts one mission end to end (W1.4/W1.6 shell driver): starts the
## registered mission on the bridge, moves the flow Loading -> Playing,
## builds the mission world under World3D and realizes the pending spawns
## (the session's spawn sink report tail) under the mission world root.
## Every step is guarded: a rejection stops the sequence with the bridge's
## structured Dictionary (never a crash, never a partial silent state).
func begin_mission(mission_id: String) -> Dictionary:
	var failure := {"disposition": "error", "error": {"reason": "mission start unavailable"}}
	if game_bridge == null:
		if debug_log != null:
			debug_log.warn("mission start skipped: bridge unavailable (mission %s)" % mission_id)
		return failure
	var started: Dictionary = game_bridge.start_mission(mission_id)
	if started.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("mission start rejected: %s" % str(started.get("error", {})))
		return started
	var entered: Dictionary = game_bridge.menu_action("loading_complete")
	if entered.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("mission flow entering playing rejected: %s" % str(entered.get("error", {})))
		return entered
	var world: Dictionary = build_mission_world(mission_id)
	# W1.6: realize the session's pending spawn outcomes (present spawns from
	# start_mission; deferred spawns grow the report and the same call
	# realizes only the new tail). Actors ride under the mission world root
	# when it exists, else under World3D.
	var realize_parent: Node = mission_world_root if mission_world_root != null else world_3d
	var spawns: Dictionary = {}
	if game_bridge.has_method("realize_pending_spawns"):
		spawns = game_bridge.realize_pending_spawns(realize_parent)
		if spawns.get("disposition", "") not in ["ok", "skipped"] and debug_log != null:
			debug_log.warn("spawn realization rejected: %s" % str(spawns.get("error", {})))
	elif debug_log != null:
		debug_log.warn("spawn realization skipped: bridge lacks realize_pending_spawns")
	return {"disposition": "ok", "start": started, "world": world, "spawns": spawns}


## Frees the current mission world (if any). Node.free() detaches a parented
## root first, so this is safe whether the root rides under World3D (the
## scene tree) or stays unparented (no World3D node); after the call the
## scene tree owns nothing of the old mission world. The W1.5 streaming stack
## is stopped FIRST (it frees its chunk nodes against the parent root — a
## freed parent would leave dangling node pointers).
func _free_mission_world() -> void:
	_stop_streaming()
	if mission_world_root != null:
		mission_world_root.free()
		mission_world_root = null
	mission_world_report = {}


## W1.5: starts the chunk-streaming stack under the given parent (the mission
## world root). Guarded on every path: without the extension / the streaming
## surface the run keeps going (the bridge returns a structured Dictionary and
## this only records it). The stack is mission-scoped — no-mission runs never
## attach it (their behavior is unchanged). Without an installation the bridge
## reports a structured "skipped" (streaming needs the terrain chunk record;
## never fabricated).
func _start_streaming(parent: Node) -> void:
	streaming_bridge = null
	streaming_report = {}
	if game_bridge == null:
		return
	if not game_bridge.has_method("start_streaming"):
		if debug_log != null:
			debug_log.info("streaming skipped: bridge lacks start_streaming")
		return
	var result: Dictionary = game_bridge.start_streaming(parent)
	streaming_report = result
	var disposition: String = result.get("disposition", "")
	if disposition == "ok":
		streaming_bridge = result.get("bridge")
		if debug_log != null:
			var stats: Dictionary = result.get("stats", {})
			debug_log.info("chunk streaming started (live %s)" % str(stats.get("streamer_live", 0)))
	elif disposition == "error" and debug_log != null:
		debug_log.warn("chunk streaming rejected: %s" % str(result.get("error", {})))
	# "skipped" (no content service) is a guarded no-op; the report keeps the
	# reason for diagnostics.


## W1.5: stops the chunk-streaming stack (detaches the streamer from the
## session, frees the chunk nodes, clears the pending queue). Must run BEFORE
## the parent node is freed (the bridge frees its nodes against it). Guarded:
## without a stack this is a no-op.
func _stop_streaming() -> void:
	if (
		streaming_bridge != null
		and game_bridge != null
		and game_bridge.has_method("stop_streaming")
	):
		game_bridge.stop_streaming()
	streaming_bridge = null
	streaming_report = {}


## W1.5 diagnostics: the streaming stats Dictionary (live/attached/evicted
## counts + the active config) of the current stack; empty without one. Tests
## and diagnostics read this (the bridge's stats() surface).
func streaming_stats() -> Dictionary:
	if streaming_bridge == null:
		return {}
	return streaming_bridge.stats()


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
