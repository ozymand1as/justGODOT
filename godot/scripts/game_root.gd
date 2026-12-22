extends Node

const JCAssetManifest = preload("res://scripts/asset_manifest.gd")
const JCDebugLog = preload("res://scripts/debug_log.gd")
const JCInputBridge = preload("res://scripts/input_bridge.gd")
const JCCameraRig = preload("res://scripts/camera_rig.gd")
const JCAnimState = preload("res://scripts/anim_state.gd")
const JCHudLayer = preload("res://scripts/hud_layer.gd")
const JCMovieLayer = preload("res://scripts/movie_layer.gd")
const JCLoadingLayer = preload("res://scripts/loading_layer.gd")
const JCPauseMenu = preload("res://scripts/pause_menu.gd")
const JCFrontendMenu = preload("res://scripts/frontend_menu.gd")
const JCSaveLoadMenu = preload("res://scripts/save_load_menu.gd")
const JCTransitionFade = preload("res://scripts/transition_fade.gd")
const JCWaterFx = preload("res://scripts/water_fx.gd")
const JCVegetationLayer = preload("res://scripts/vegetation_layer.gd")
const JCPropBatchLayer = preload("res://scripts/prop_batch_layer.gd")
const JCParticleLayer = preload("res://scripts/particle_layer.gd")
const JCShadowCasterSet = preload("res://scripts/shadow_caster_set.gd")
const JCShaderPixelProbe = preload("res://scripts/shader_pixel_probe.gd")

## Emitted when the pause menu's Quit-to-desktop action runs (before the tree
## actually quits). Tests observe it without a tree; a real run then quits.
signal quit_requested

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
## W4.4 parachute presentation: last_snapshot["flight"] (the phase-12 flight
## read-outs: active/phase/phase_name/altitude_agl/speed/deploy_prompt/
## canopy_open/phase_time/state_hash) drives the canopy mesh, the flight HUD
## label and the flight clip playback — presentation only, never mutates
## simulation. The canopy RBMDL resolves from archive record 3863906151
## (decoded: 646 verts / 1368 indices, one DiffuseAlpha material); its cloth
## texture is a deterministic PROCEDURAL pattern — the original
## equi_10_parachute_1.dds pixels are NOT decoded (labelled
## texture_pixels=procedural). W4.5 clip playback (landed): the clip SARC is
## record 3684687211 (decoded census, variant 2, 286 entries) holding the 12
## flight clip names (mhfreefall.anim 2.200 s, freefall_trn_lft/rgt 1.000 s,
## freefall_pullcord 0.467 s, chute_unfolding 1.767 s, chute_fwd 2.200 s,
## chute_trn_lft/rgt 1.000 s, chute_brake 1.667 s, land_chute 0.833 s,
## mhchute 2.200 s, chute_detach 1.400 s); JCGameBridge.
## content_resolve_sarc_entry(3684687211, "<name>.anim") resolves them into
## the player character at build time. The phase -> clip mapping and the loop
## policy are NATIVE (ANIM v2 carries no loop flags — the W3.1 report): one
## documented table (FLIGHT_CLIP_BY_PHASE + FLIGHT_LOOPING_CLIPS). The seek
## time is the snapshot's flight.phase_time (already inside the canonical
## flight hash), wrapped or clamped per the loop policy — the same
## deterministic contract as apply_anim_cursor. Under the open canopy the
## held-action clips take over from chute_fwd (native precedence: braking >
## steering > glide, driven by the snapshot's flight.turn/flight.braking
## read-outs, both already inside the canonical flight hash). The remaining
## census clips (freefall_trn_*, mhchute, chute_detach) resolve but stay
## UNREACHABLE: the snapshot carries no freefall-steering/mhchute/detach
## read-outs yet (W5 exposes them); an unresolved clip is a labelled skip,
## never a crash.
##
## W2.3/W2.4 sky + water (landed): initialize() builds the sky/atmosphere
## (WorldEnvironment with a ProceduralSkyMaterial + FOG_MODE_DEPTH fog + the
## DirectionalLight3D, all mapped from the native §5.10 constants via
## JCGameBridge.sky_setup_report() — the report is the single source) and
## the water surface (W14.12: the decoded §5.5 clipmap ArrayMesh that follows
## the camera on 32 m crossings, or the labelled single-PlaneMesh fallback
## when no terrain heightfield is attached; the jc_water ShaderMaterial and
## the t3 texture record 2815089603 resolve from the archive, a miss stands
## the diagnostic checker in). Both guarded
## (no extension / no World3D keeps the run going), headless-safe and
## presentation-only (never mutates simulation). The Godot mapping is a
## built-in mapping — no new .gdshader files (the library stays 17).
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

## W2.9 frame-4230 capture mode (frontend gate loop): `godot --path godot --
## --frame4230[=PATH]` (or the tools/capture_frame4230.gd driver) places the
## live Camera3D at the decoded section 5.11 frame-4230 transform (single
## source: JCWorldAssembler.frame_camera_params(), the same composition as the
## "Frame4230Camera" scene node), waits a fixed number of rendered frames and
## saves one PNG (default build/frame4230_capture.png through
## res://../build/). Optional flags: --frame4230-mission=A1M1 loads a mission
## first, --frame4230-warmup=N sets the frame count (default 8, deterministic
## - no wall clock), --frame4230-size=WxH sets the window (default 640x480,
## the oracle size; the decoded FOV 65 is the VERTICAL FOV and reproduces the
## oracle projection matrix 1.17726/1.56969 exactly at 4:3), and
## --frame4230-keep-hud / --frame4230-keep-player keep what the composition
## baseline rendered off (the m11 re-measure used --hud off --no-player).
## --frame4230-minimap[-bake] composes one minimap frame around the decoded
## camera eye and shows the HUD minimap (the bake variant draws the C5
## world-data bake as the raster) for an oracle-crop compare.
## --frame4230-mask[=PATH] also saves the projected shadow-mask target and
## prints its contract statistics plus the receiver UV rows (C2 evidence).
## The mode is headless-safe: without a display server it prints a labelled
## SKIP with the frontend instructions and writes nothing. On a presented
## frame the capture also enables the projected shadow mask (C2) with the real
## casters of the followed 64 m cell. The printed gate command
## is tools/frame4230_gate.py with the reference from
## $JC_FRAME4230_REFERENCE (the oracle PPM is external, never committed).
##
## C6 shader pixel probe: `godot --path godot -- --shader-pixels[=DIR]`
## renders each of the 17 M13 shaders (godot/shaders/*.gdshader) on one fixed
## quad at 256x256 into DIR (default build/shader_pixels/, ignored), prints the
## 64-bit FNV-1a hash of each RGBA image and a coarse sanity check (non-black;
## dominant channel for the sky/env-cube, water and emissive families) and
## writes DIR/hashes.txt. Headless-safe: without a rendering driver it prints
## a labelled SKIP with the user-run command and writes nothing. Cross-GPU
## variance is out of scope: a hash is evidence for one host, never a pinned
## golden.

## W13.4 diagnostics dump: `godot --path godot -- --diagnostics[=PATH]` writes
## the W13.2 canonical text report (jc_diagnostics + the presentation-only
## companion + the archive content census) to PATH (default
## build/diagnostics.txt, ignored), every --diagnostics-interval=N fixed ticks
## (default 120, 0 = boot and exit only) and once on exit. `--diagnostics=-`
## prints to stdout. The dump is read-only over simulation state and is
## refused inside the original installation. See docs/user-guide.md.

## Fixed simulation rate from implementation plan 6.1.
const FIXED_TICKS_PER_SECOND: int = 120
const FIXED_DT: float = 1.0 / float(FIXED_TICKS_PER_SECOND)

## --- W2.9 frame-4230 capture mode -----------------------------------------
## The user-arg flag (everything after `--` on the Godot command line), the
## deterministic warm-up frame count (rendered frames after the camera is
## placed, before the PNG is saved), the oracle capture size and the default
## output (build/ is ignored; the capture is never committed).
const FRAME4230_FLAG: String = "--frame4230"
const FRAME4230_DEFAULT_OUTPUT: String = "res://../build/frame4230_capture.png"
const FRAME4230_DEFAULT_WARMUP: int = 8
const FRAME4230_DEFAULT_SIZE: Vector2i = Vector2i(640, 480)
## C2 mask evidence capture: `--frame4230-mask[=PATH]` also saves the
## projected shadow-mask target (the 1024^2 SubViewport) and prints its
## contract statistics (white clear fraction, non-white caster coverage,
## bbox, RGBA FNV hash) plus the receiver UV rows. Empty = not requested.
const FRAME4230_MASK_FLAG: String = "--frame4230-mask"
const FRAME4230_MASK_DEFAULT_OUTPUT: String = "res://../build/frame4230_mask.png"

## --- C6 shader pixel probe -------------------------------------------------
## `--shader-pixels[=DIR]` renders the 17 shaders offscreen (256x256 each) into
## DIR (default build/shader_pixels/, ignored) and records 64-bit hashes plus
## the coarse sanity assertions.
const SHADER_PIXELS_FLAG: String = "--shader-pixels"
const SHADER_PIXELS_DEFAULT_OUTPUT_DIR: String = "res://../build/shader_pixels"

## --- W13.4 diagnostics dump ------------------------------------------------
## `godot --path godot -- --diagnostics[=PATH]` writes the W13.2 canonical
## diagnostics text (report + presentation report + content census) to PATH
## (default build/, ignored) after boot, every --diagnostics-interval=N fixed
## ticks (default 120 = once per simulated second, 0 = boot and exit only) and
## once when the node leaves the tree. `--diagnostics=-` prints to stdout.
## The dump never enters simulation state and is never written inside the
## original installation (asset_manifest.is_inside_installation refuses it).
const DIAGNOSTICS_FLAG: String = "--diagnostics"
const DIAGNOSTICS_INTERVAL_FLAG: String = "--diagnostics-interval="
const DIAGNOSTICS_DEFAULT_OUTPUT: String = "res://../build/diagnostics.txt"
const DIAGNOSTICS_DEFAULT_INTERVAL: int = 120

## W4.4 parachute: the canopy RBMDL record id (DECODED: the A1M1 canopy mesh,
## 646 verts / 1368 indices, one DiffuseAlpha material; docs decoding census).
## The cloth texture is procedural (the original equi_10_parachute_1.dds pixels
## are NOT decoded), and the height offset is a native visual choice.
const CANOPY_RBM_RECORD_ID: int = 3863906151
const CANOPY_TEXTURE_SIZE: int = 128
const CANOPY_COLOR := Color(0.82, 0.16, 0.16, 0.92)
const CANOPY_HEIGHT_OFFSET: float = 3.0  # m above the snapshot player position
const CANOPY_NODE_NAME: String = "ParachuteCanopy"
const FLIGHT_HUD_NODE_NAME: String = "FlightHUD"
## W5.5 minimal objective HUD label (W9 builds the real HUD panel).
const MISSION_HUD_NODE_NAME: String = "MissionHUD"
## W5.6 command-state HUD label (HUD flags, FMV queue label, status flags;
## W9/W10/W11 replace the placeholders).
const COMMAND_HUD_NODE_NAME: String = "CommandHUD"
## W5.4 sequencer fade overlay node name (a full-rect ColorRect over the HUD).
const SEQUENCE_FADE_NODE_NAME: String = "SequenceFade"
## W9.2 HUD node layer: the HudLayer Control under the scene's HudLayer
## CanvasLayer (main.tscn keeps the CanvasLayer; the Control tree is built
## lazily on the first HUD update so bare-root runs stay untouched).
const HUD_ROOT_NODE_NAME: String = "HudRoot"
## W11.3 overlay node names (under MenuLayer, else HudLayer, else this root).
const LOADING_NODE_NAME: String = "LoadingLayer"
const PAUSE_MENU_NODE_NAME: String = "PauseMenu"
## W11.6 modal save/load menu node name (child of the overlay parent, above the
## pause menu).
const SAVE_LOAD_MENU_NODE_NAME: String = "SaveLoadMenu"
## W11.2 front-end menu node (frontend_menu.gd) under MenuLayer (or this root
## when the scene has none).
const FRONTEND_MENU_NODE_NAME: String = "FrontendMenu"
## W11.6 slot home: a user:// directory, NEVER inside the installation. The
## bridge receives its globalized absolute path.
const SAVE_DIRECTORY: String = "user://saves"
## W14.24 FMV: the untracked video import root and the subject index
## tools/convert_mission_fmv.py writes there (mission subject -> converted
## metadata.json). The index is the single owner of the native subject
## mapping; this root only registers what it lists.
const VIDEO_IMPORT_DIR: String = "res://../build/import/video"
const MISSION_MOVIE_INDEX_NAME: String = "mission_movies.json"
## W11.6 autosave slot written when the mission VM services a checkpoint.
const AUTOSAVE_SLOT: int = 0
## W11.3: the pause action bit (kJCInputActionPause; mirrors input_bridge.gd
## ACTION_BITS["jc_pause"] and player_controller.hpp).
const PAUSE_ACTION_BIT: int = 256
## W11.3: the pause sub-state bit of the native snapshot (kJCGameSubstatePaused,
## game_session.hpp).
const SESSION_SUBSTATE_PAUSED: int = 2
## W11.6: the save/load modal sub-state bit (kJCGameSubstateSaveLoadModal).
const SESSION_SUBSTATE_SAVE_LOAD: int = 4
## W11.3 native transition fade duration in fixed ticks: 24 ticks = 0.2 s at
## 120 Hz. No fade duration is decoded (docs/decoding-reference.md is silent).
const TRANSITION_FADE_TICKS: int = 24
## W11.3 native music duck while paused (no decoded pause-audio rule exists;
## the W10 audio bridge owns playback, this only lowers the Music bus player).
const PAUSE_MUSIC_DUCK_DB: float = -12.0

## W4.5 flight clip playback: the clip SARC record id (DECODED census: variant
## 2, 286 entries, the 12 flight clip names below). Entry names carry the
## ".anim" extension (content_resolve_sarc_entry convention).
const FLIGHT_CLIP_SARC_RECORD_ID: int = 3684687211
const FLIGHT_CLIP_NAMES: Array[String] = [
	"mhfreefall", "freefall_trn_lft", "freefall_trn_rgt", "freefall_pullcord",
	"chute_unfolding", "chute_fwd", "chute_trn_lft", "chute_trn_rgt",
	"chute_brake", "land_chute", "mhchute", "chute_detach",
]

## The native phase -> clip mapping (LABELLED native: ANIM v2 carries no loop
## flags and no shipped state->clip evidence for flight — the W3.1 report).
## Keys are the snapshot's flight.phase_name values; "gliding" splits on
## canopy_open (still unfolding vs. flying under the canopy — under the open
## canopy the held-action clips below take over; see flight_clip_for).
const FLIGHT_CLIP_BY_PHASE: Dictionary = {
	"freefall": "mhfreefall",
	"deploying": "freefall_pullcord",
	"gliding": "chute_unfolding",
	"landing": "land_chute",
}
const FLIGHT_GLIDE_OPEN_CLIP: String = "chute_fwd"
## The W4.5 held-action canopy clips (LABELLED native): steering left/right
## and braking under the open canopy, driven by the snapshot's flight.turn /
## flight.braking read-outs (native precedence: braking > steering > glide).
const FLIGHT_STEER_LEFT_CLIP: String = "chute_trn_lft"
const FLIGHT_STEER_RIGHT_CLIP: String = "chute_trn_rgt"
const FLIGHT_BRAKE_CLIP: String = "chute_brake"

## The native loop policy (LABELLED native; one documented table because ANIM
## v2 has no loop flags): looping clips wrap phase_time by the clip duration;
## every other clip clamps to the duration and holds the last frame. The
## held-action clips loop while held (native: a one-shot steering clip would
## freeze on its last frame for the whole held input).
const FLIGHT_LOOPING_CLIPS: Dictionary = {
	"mhfreefall": true,
	"chute_fwd": true,
	"chute_trn_lft": true,
	"chute_trn_rgt": true,
	"chute_brake": true,
}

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
## W11.1 FMV playback node (movie_layer.gd) under the scene's MovieLayer (or
## this root when the scene has none). It observes the snapshot command-state
## and reports finishes; it never feeds the mission token itself.
var movie_control: JCMovieLayer = null
## Movie queue drops already forwarded to the diagnostics counter (delta
## bookkeeping; presentation-only, never part of the simulation hash).
var _movie_drops_reported: int = 0
## W11.3 loading overlay (loading_layer.gd) under HudLayer/MenuLayer/the root.
## Lazily created by begin_loading(); null until then and after a re-init.
var loading_layer: JCLoadingLayer = null
## W11.3 pause menu (pause_menu.gd) under the same parent. Lazily created by
## the first pause state change; never sets SceneTree.paused (the session keeps
## ticking; pause gates input only).
var pause_menu: JCPauseMenu = null
## W11.6 modal save/load menu (save_load_menu.gd): the pause gate's
## save_load_modal sub-state UI. Lazily created when opened; never owns slot
## files itself (JCGameBridge does).
var save_load_menu: JCSaveLoadMenu = null
## W11.6: true while the save/load modal is open (the pause gate stays engaged
## and the native save_load_modal sub-state bit is mirrored to the session).
var save_load_modal_open: bool = false
## W11.2 front-end menu (frontend_menu.gd) under MenuLayer. Lazily created by
## _ensure_frontend_menu() and shown at boot / after a mission.
var frontend_menu: JCFrontendMenu = null
## W14.27: the user:// settings profile was loaded into the menu model.
var frontend_settings_loaded: bool = false
## W14.27: HUD master switch from the front-end settings (gates the HUD).
var frontend_hud_enabled: bool = true
## W14.27: native prop LOD distance scale from Scene Complexity.
var frontend_lod_scale: float = 1.0
## The mission started last from the front end (Retry/next-mission flow).
var active_mission_id: String = ""
## W11.5: true once the complete/fail screen was shown for the current mission
## (reset when a mission starts).
var _mission_result_shown: bool = false
## W11.6 autosave bookkeeping: the checkpoint count already persisted. Session
## state like the other drain cursors (replay-safe, no wall clock).
var last_checkpoints_served: int = 0
## W11.3 deterministic transition fade controller (transition_fade.gd) driving
## the W9.2 blackscreen element from ticks. Null until the first fade request.
var transition_fade: JCTransitionFade = null
## W11.3 pause state: the input gate flag (not a clock stop). _pause_held_last
## is the raw pause-bit edge tracker; _pause_toggle_pulse sends exactly one
## pause bit on the next frame after a menu-driven pause/resume (the native
## session toggles its pause sub-state on the rising edge).
var paused: bool = false
var _pause_held_last: bool = false
var _pause_toggle_pulse: bool = false
## W11.3 native music duck bookkeeping: the volume saved when the duck lands.
var _music_ducked: bool = false
var _music_volume_before_pause: float = 0.0
var audio_node: Node = null
var music_player: AudioStreamPlayer = null
var sfx_player: AudioStreamPlayer = null
var dialogue_player: AudioStreamPlayer = null

## W10: the 3D listener synced to the camera basis (created under the camera on
## first use) and the one-time audio-attach guard.
var audio_listener: AudioListener3D = null
var audio_attached: bool = false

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

## W3.4 player visuals: the JCCharacterBridge instance and the character it
## built on PlayerRig (Skeleton3D owning the AnimationPlayer + skinned
## MeshInstance3D). Null without the extension / an installation / PlayerRig
## — every consumer null-checks (headless-safe: the rig keeps the existing
## empty structure when nothing resolves).
var character_bridge: RefCounted = null
var player_character: Skeleton3D = null
## The W3.4 weapon-attach socket: BoneAttachment3D on the rig's hand bone
## (attach_right on the shipped/stand-in rigs; see _weapon_socket_bone).
## The weapon mesh itself attaches in W6.4/W7 — this is the socket seam only.
var weapon_socket: BoneAttachment3D = null
## The build/stand-in report of the attached character (provenance labels,
## resolved source names); empty until a character built.
var player_character_report: Dictionary = {}
## The W3.3 animation driver state: the last cursor state the character was
## posed with (int; -1 = none yet) and the per-state clip table
## (JCAnimState.STATE_CLIPS, labelled native). Driven from last_snapshot in
## step_once().
var _applied_anim_state: int = -1

## The W4.5 flight clip driver state: the last flight clip the character was
## posed with ("" = none yet) and the once-per-run skip note (an unresolved
## clip is reported once, never per tick, never crashes). Reset with the
## character (the clip list belongs to the built character).
var _applied_flight_clip: String = ""
var _flight_clip_skip_noted: bool = false

## W4.4 parachute visuals: the canopy MeshInstance3D built from the canopy
## RBMDL record and the flight HUD label under HudLayer. Null until built —
## guarded on every path (no extension / no content / no HudLayer keeps the
## run going). The canopy stays hidden until the snapshot reports it open;
## _canopy_build_attempted makes the driver's lazy build once-per-run (a
## failed build is never retried per tick).
var canopy_instance: MeshInstance3D = null
var canopy_report: Dictionary = {}
var flight_hud: Label = null
## W5.5 minimal objective HUD label (objective text, counters, outcome). Null
## until the first mission snapshot or without a HUD layer; W9 builds the real
## HUD panel.
var mission_hud: Label = null
## W5.6 command-state HUD label (HUD flags, FMV queue label, status flags).
## Null until the first command-state snapshot or without a HUD layer; W9/W10/
## W11 replace the placeholder.
var command_hud: Label = null
## The W9.1 HUD art resources from JCGameBridge.hud_art(): {textures: {name:
## Texture2D}, fonts: {family: FontFile}, ...}. Empty without the extension, an
## installation or a successful art build. W9.2 consumes these to build nodes;
## this step only loads them.
var hud_art: Dictionary = {}
## The W9.2/W9.3 HUD node layer (hud_layer.gd Control) under the scene's
## HudLayer CanvasLayer. Null until the first HUD update (lazy: bare-root runs
## and tests that never touch the HUD create nothing). The legacy label
## members below point into this tree once it exists.
var hud_control: JCHudLayer = null
## W9.4 minimap driver state: the decoded zoom z carried between frames (the
## bridge advances it with the decoded curve from hspeed/dt) and the last
## heading (derived natively from the player velocity while moving, kept
## otherwise so a standing player keeps the last facing).
var minimap_zoom_z: float = 0.5
var _minimap_heading: float = 0.0
## W6 combat presentation: the simple muzzle-flash node (an unshaded quad at
## the weapon socket or camera), its remaining fixed-tick lifetime, the
## labelled audio skips and the edge-detection read-outs of the last
## presented shot sequence / fire sound id / destroyed spawn index.
## Presentation only; never feeds the simulation.
var muzzle_flash: MeshInstance3D = null
var muzzle_flash_ticks_left: int = 0
var combat_audio_skips: int = 0
var _last_shot_sequence: int = 0
var _last_fire_sound_id: int = -1
var _last_destroyed_index: int = -1
## Spawn index -> realized actor node of the current mission (destroyed swap).
var _actor_nodes_by_spawn: Dictionary = {}
## Destroyed spawn index -> recorded destroyed `.lod` label.
var _destroyed_labels: Dictionary = {}
## Fixed ticks the muzzle quad stays visible after a shot (presentation).
const MUZZLE_FLASH_TICKS: int = 3
## W7.4 mounted-gun presentation: the mount muzzle quad (parented to the world
## at the gun muzzle), its remaining fixed-tick lifetime, the last presented
## shot count (edge detection) and the labelled audio skip counter.
## Presentation only; never feeds the simulation.
var mounted_muzzle_flash: MeshInstance3D = null
var mounted_muzzle_flash_ticks_left: int = 0
var _last_mounted_gun_shots: int = 0
var mounted_gun_audio_skips: int = 0
## W6.5/W6.6 presentation read-outs: the projectile/ragdoll rows of the last
## snapshot, the last material impact token, the impact-edge counter and the
## fixed-tick flash lifetime. Minimal native visuals only (the shared muzzle
## quad flashes; ragdoll rows park the actor node and keep the pose hash as
## metadata for the bone driver). Presentation only; never feeds simulation.
var projectile_rows: Array = []
var ragdoll_rows: Array = []
var last_impact_effect: String = ""
var _last_projectile_impacts: int = 0
var _last_projectile_explosions: int = 0
const PROJECTILE_FLASH_TICKS: int = 2
## W8.3 water contact presentation: the live one-shot emitters spawned from the
## snapshot water_fx block (bounded by JCWaterFx.MAX_LIVE_EMITTERS) and the
## labelled skip counters (no audio bridge / unresolved bank name / no node).
## Presentation only; never feeds simulation.
var water_fx_live: Array = []
var water_fx_skips: int = 0
var water_audio_skips: int = 0
## W5.4 sequencer fade overlay (full-rect ColorRect under HudLayer). Null
## until the first fade request or without a HUD layer.
var sequence_fade_rect: ColorRect = null
var _canopy_build_attempted: bool = false

## W2.3 sky/atmosphere: the WorldEnvironment (ProceduralSkyMaterial +
## FOG_MODE_DEPTH fog) and the DirectionalLight3D built from the native
## §5.10 constants via JCGameBridge.sky_setup_report() — the report is the
## single source (constants, fog landing, sky colour mapping and the light
## basis all come from the pure seam). Null without the extension (a bare
## CI checkout never needs the binary); headless-safe (plain nodes).
const SKY_ENVIRONMENT_NODE_NAME: String = "SkyEnvironment"
const SKY_LIGHT_NODE_NAME: String = "SunLight"
var sky_environment: WorldEnvironment = null
var sky_light: DirectionalLight3D = null
## The full sky_setup_report() Dictionary (constants/fog/sky_material/
## ambient/directional_light/gaps); empty until built.
var sky_report: Dictionary = {}

## W2.4 water surface: the water plane at the decoded water level (70) with
## the jc_water ShaderMaterial. The coverage rule + material come from the
## pure seam (water_render_report / build_water_material); the t3 texture
## (record 2815089603) resolves from the archive through the bridge — a
## miss/error stands the diagnostic checker in (labelled fallback, never
## fabricated). Null without the extension / World3D — every consumer
## null-checks (the guarded path never fails a run).
const WATER_SURFACE_NODE_NAME: String = "WaterSurface"
var water_mesh_instance: MeshInstance3D = null
## The full water_render_report() Dictionary (geometry/clipmap/scene_coverage/
## texture/uniforms/hash); empty until built.
var water_report: Dictionary = {}
## W14.12 (C1): the live per-camera clipmap plan (tiles/triangles/mesh hash)
## from JCGameBridge.water_clipmap_plan; the 32 m recentre anchor and the
## mission world assembly's source origin Y (0 = global sea level fallback).
var water_clipmap_report: Dictionary = {}
var water_anchor: Vector2i = Vector2i(2147483647, 2147483647)
var water_scene_origin_y: float = 0.0
## "decoded_clipmap" or "single_plane_fallback" (the labelled native plane).
var water_geometry: String = ""

## W2.6 vegetation: the MultiMesh instancing layer (one MultiMeshInstance3D
## per type) attached under World3D. The plan comes from
## JCGameBridge.vegetation_plan_report() around the player start; atlases
## resolve from the content service through JCTextureBridge (a miss keeps the
## diagnostic checker). Null without the extension / World3D - every consumer
## null-checks.
const VEGETATION_LAYER_NODE_NAME: String = "VegetationLayer"
var vegetation_layer: Node3D = null
## The last vegetation build report (types/instances/skips/fallbacks/hash);
## empty until built.
var vegetation_report: Dictionary = {}

## W13.1 static prop batching: the prop batch layer over the mission world's
## static WorldInstance_* nodes (one MultiMeshInstance3D per shared family,
## LOD-selected by distance). Actor gameplay nodes never enter it. Null
## outside a mission world; freed with the mission world root.
const PROP_BATCH_LAYER_NODE_NAME: String = "PropBatchLayer"
var prop_batch_layer: Node3D = null
## The last prop batching report (families/batches/budget/LOD/attach order/
## plan hash); empty until built.
var prop_batching_report: Dictionary = {}

## W2.5 projected shadow mask: the 1024^2 SubViewport (white clear, own
## World3D), its orthographic light camera oriented by the decoded §5.6 light
## basis, the caster root carrying the jc_shadow_mask coverage override
## material and the HUD TextureRect that composites the mask (multiply).
## Null without the extension / World3D / HudLayer - every consumer
## null-checks (the guarded path never fails a run; headless-safe: the dummy
## renderer produces empty mask pixels, never a crash).
const SHADOW_VIEWPORT_NODE_NAME: String = "ShadowMaskViewport"
const SHADOW_CAMERA_NODE_NAME: String = "ShadowLightCamera"
const SHADOW_CASTER_ROOT_NODE_NAME: String = "ShadowCasters"
const SHADOW_OVERLAY_NODE_NAME: String = "ShadowOverlay"
var shadow_viewport: SubViewport = null
var shadow_camera: Camera3D = null
var shadow_caster_root: Node3D = null
var shadow_overlay: TextureRect = null
## The jc_shadow_mask caster coverage material (black writers).
var shadow_material: ShaderMaterial = null
## The full shadow_render_report() Dictionary (target/receiver/light/
## projection/casters/follow/overlay/hash); empty until built.
var shadow_report: Dictionary = {}
## A/B toggle: the square mask stays opt-in (§5.6). False stops the mask
## render and hides the overlay; set_shadow_enabled() flips it.
var shadow_enabled: bool = false
## The followed box centre (64 m cells; presentation only, never simulation).
var shadow_centre: Vector3 = Vector3.ZERO
## The last real-caster collection report (counts, culled, cell, plan hash,
## simulation-hash before/after). Empty before the mask pass exists.
var shadow_caster_report: Dictionary = {}

## Integer simulation tick. It only advances in step_once(), never in _process.
var tick: int = 0
## Last delta handed to step_once(). Diagnostics only; it never scales the tick.
var last_step_dt: float = 0.0
var initialized: bool = false

## W2.9 capture mode: forced by the tools/capture_frame4230.gd driver before
## the node enters the tree (the normal `--frame4230` path parses user args),
## active while the warm-up countdown runs, and the parsed options.
var frame4230_capture_forced: bool = false
var frame4230_capture_active: bool = false
var frame4230_capture_options: Dictionary = {}
var _frame4230_warmup_left: int = 0

## C6 shader pixel probe: active while the offscreen 17-shader capture runs,
## the parsed options, the probe viewport/quad, the fixed sampler inputs, the
## next shader index, whether the current material was already configured (one
## rendered frame per shader) and the recorded entries.
var shader_pixels_capture_active: bool = false
var shader_pixels_capture_options: Dictionary = {}
var _shader_pixels_viewport: SubViewport = null
var _shader_pixels_quad: MeshInstance3D = null
var _shader_pixels_textures: Dictionary = {}
var _shader_pixels_index: int = 0
var _shader_pixels_configured: bool = false
var _shader_pixels_entries: Array[Dictionary] = []

## W13.4 diagnostics dump: enabled by the user-arg flag, the output path
## (res://, user:// or absolute), the periodic interval in fixed ticks
## (0 = boot + exit only) and how many dumps were written.
var diagnostics_dump_enabled: bool = false
var diagnostics_dump_path: String = DIAGNOSTICS_DEFAULT_OUTPUT
var diagnostics_dump_interval: int = DIAGNOSTICS_DEFAULT_INTERVAL
var diagnostics_dump_count: int = 0


func _ready() -> void:
	initialize()
	_maybe_start_frame4230_capture()
	_maybe_start_shader_pixels()
	_maybe_start_diagnostics()


## W13.4: a final dump when the node leaves the tree (window close, quit, or a
## test removing the node) so the last state is never lost. No-op unless the
## --diagnostics flag enabled it.
func _exit_tree() -> void:
	if diagnostics_dump_enabled:
		dump_diagnostics()


func _physics_process(delta: float) -> void:
	# Capture modes freeze the simulation: the camera and the world are a
	# still frame, so the PNG is deterministic (no wall clock, no ticks).
	if frame4230_capture_active or shader_pixels_capture_active:
		return
	step_once(delta)


## Presentation frame (W4.2 + W1.5): drives the camera rig once per RENDERED
## frame (not per simulation tick) from the last snapshot, then drains the
## chunk-streaming adapter's pending queue (one bounded batch per frame). The
## rig and the drain are presentation/main-thread only — they never mutate
## simulation state, and the render delta they receive never enters
## JCInputFrame or the canonical hash. The aim FOV variant mirrors the jc_aim
## input action (frontend wiring; headless reads it as not held).
func _process(delta: float) -> void:
	if shader_pixels_capture_active:
		_shader_pixels_capture_tick()
		return
	if frame4230_capture_active:
		# Capture owns the camera: no rig, no sequencer override. Streaming
		# still drains so the mission chunks materialize behind the camera.
		_streaming_frame()
		_frame4230_capture_tick()
		return
	if camera_rig != null:
		camera_rig.aiming = Input.is_action_pressed("jc_aim")
		var flow: String = game_bridge.flow_state() if game_bridge != null else ""
		camera_rig.update_frame(last_snapshot, flow, delta)
	# W5.4: the sequencer camera override and fade are applied after the rig
	# (the override wins while a sequence is active). Presentation only.
	apply_sequencer_presentation(last_snapshot)
	# W2.5: the shadow box follows the final camera (64 m cells; opt-in).
	_update_shadow_mask()
	# W14.12 (C1): the water clipmap recentres on 32 m eye crossings.
	_update_water_clipmap()
	_streaming_frame()
	# W10: listener sync + director event flush (presentation only).
	_audio_frame()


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
	# C4 capture: the still frame is composed around the frame-4230 camera, so
	# the streamer follows the camera instead of the untouched spawn player.
	if frame4230_capture_active and camera != null:
		position = [camera.global_position.x, camera.global_position.y, camera.global_position.z]
	if position is Array and position.size() == 3:
		streaming_bridge.set_player_cell(float(position[0]), float(position[2]))
	streaming_bridge.drain_pending()


## W10 audio frame: attaches the bridge's player roots once (the Audio node for
## 2D buses, World3D for the 3D pool), syncs the listener to the camera basis
## and flushes the director's events into the players. Presentation only: it
## never mutates simulation state; guarded so a run without the extension, the
## scene nodes or an installation keeps going.
func _audio_frame() -> void:
	if game_bridge == null or not game_bridge.has_method("audio_attach"):
		return
	if not audio_attached:
		var attached: Dictionary = game_bridge.audio_attach(audio_node, world_3d)
		audio_attached = attached.get("disposition", "") == "ok"
		if not audio_attached:
			return
	if camera != null and camera.is_inside_tree():
		if audio_listener == null or not is_instance_valid(audio_listener):
			audio_listener = AudioListener3D.new()
			audio_listener.name = "AudioListener"
			camera.add_child(audio_listener)
			audio_listener.make_current()
		audio_listener.global_transform = camera.global_transform
		if game_bridge.has_method("audio_set_listener"):
			game_bridge.audio_set_listener(camera.global_transform)
	if game_bridge.has_method("audio_poll"):
		game_bridge.audio_poll()


## Drops the W10 audio binding: stops the previous bridge's voices when it still
## exists, frees the listener node and clears the attach guard. The players the
## old bridge created under the scene nodes die with the scene nodes' owner (the
## new bridge re-binds them by name).
func _teardown_audio() -> void:
	if game_bridge != null and game_bridge.has_method("audio_stop_all"):
		game_bridge.audio_stop_all()
	if audio_listener != null and is_instance_valid(audio_listener):
		audio_listener.queue_free()
	audio_listener = null
	audio_attached = false


## Builds the M0 services plus the game bridge and the scene-node references.
## Safe to call again; it resets the tick to zero.
func initialize(root_path: String = "") -> void:
	# W10: stop any audio from a previous run (voices, queued players) and drop
	# the synced listener before the new bridge is created.
	_teardown_audio()
	# W1.5: stop any streaming stack from a previous initialize() (the old
	# bridge detaches its streamer + frees its chunk nodes) before the new
	# services are created.
	_stop_streaming()
	# W9.2: drop the HUD node tree from a previous run first (its labels are
	# the legacy members freed below).
	_free_hud()
	# W4.4: drop any canopy/HUD from a previous run (re-initialize is a fresh
	# composition; the scene nodes below are re-resolved).
	_free_flight_visuals()
	_free_mission_hud()
	_free_command_hud()
	# W11.1: drop the FMV node (its players) from a previous run.
	_free_movie_layer()
	# W11.3: drop the loading/pause overlays and the pause gate from a
	# previous run (re-initialize is a fresh composition).
	_free_loading_layer()
	_free_pause_menu()
	_free_save_load_menu()
	_free_frontend_menu()
	_reset_pause_state()
	transition_fade = null
	last_checkpoints_served = 0
	# W5.4: drop the sequencer fade overlay from a previous run.
	_free_sequence_visuals()
	# W2.3/W2.4: drop any sky/water from a previous run (re-initialize is a
	# fresh composition; the scene nodes below are re-resolved).
	_free_sky()
	_free_water()
	_free_vegetation()
	_free_particle_layer()
	_free_shadow_mask()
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
	# W6.2: enable player combat when the bridge and installation content are
	# available (empty ids = the bridge's native default loadout). Guarded: a
	# bare run without the extension/content skips it.
	if game_bridge != null and game_bridge.has_method("configure_combat"):
		var combat: Dictionary = game_bridge.configure_combat([])
		if combat.get("disposition", "") not in ["ok", "skipped"] and debug_log != null:
			debug_log.warn("combat configuration rejected: %s" % str(combat.get("error", {})))
	# W11.6: hand the bridge its slot home (the globalized user:// directory,
	# never the installation). Guarded: without the extension this is a no-op.
	configure_save_directory()
	_create_input_bridge()
	_resolve_scene_nodes()
	# W11.2: the front-end menu layer (the authored menu surface, separate
	# from the W11.3 pause overlay). Guarded: without the scene it still builds
	# under this root with the native fallback plan.
	_create_frontend()
	# W11.1: the FMV playback node (needs the resolved MovieLayer parent and
	# the optional bridge as its pure timing-helper source).
	_create_movie_layer()
	# W9.1: the HUD art/font resources (guarded: without the extension or an
	# installation the dictionary stays empty and every consumer null-checks).
	_load_hud_art()
	_create_camera_rig()
	_load_terrain()
	# W2.3/W2.4: the sky/atmosphere + the water surface (guarded; without the
	# extension or a World3D node the run keeps going — the sky/water are
	# presentation, never simulation).
	_create_sky()
	_create_water()
	# W2.6: the vegetation instancing layer (guarded; presentation only).
	_create_vegetation()
	# W2.7: the particle/effect layer (guarded; presentation only).
	_create_particle_layer()
	# W2.5: the projected shadow-mask pass + HUD composite (A/B opt-in).
	_create_shadow_mask()
	# W3.4: the player character on the rig (guarded; a skipped build keeps
	# the existing empty structure and the run continues).
	build_player_character()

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
## (CAPTURED while playing and not paused, VISIBLE otherwise; headless runs
## skip the write).
##
## W11.3 loading/transition/pause: every tick also advances the tick-driven
## overlay fades (loading fade-out, transition fade on the W9.2 blackscreen).
## While playing, the sampled frame passes the deterministic pause gate:
## the pause action toggles `paused` on its rising edge, the input bridge gates
## the axes/actions while paused, and the session keeps stepping (pause is an
## input gate, NOT a clock stop: src/runtime/game_session.hpp W0.4/W0.6).
func step_once(dt: float) -> void:
	if not initialized:
		initialize()
	tick += 1
	last_step_dt = dt
	_drive_overlays()
	if game_bridge != null and game_bridge.flow_state() == "playing":
		var frame: Dictionary = {}
		if input_bridge != null:
			frame = input_bridge.sample_frame()
		# W11.3: if the native pause sub-state outlived a menu-flow detour
		# (it is session state, never reset by a flow transition), send one
		# pulse to clear it so the gate and the session stay in lockstep.
		if not paused and not _pause_toggle_pulse and _session_paused():
			_pause_toggle_pulse = true
		# W11.3: gate the frame and keep the session pause sub-state in sync.
		frame = apply_pause_input(frame)
		_update_mouse_capture()
		var result: Dictionary = game_bridge.step_input_dict(frame)
		if result.get("disposition", "") == "ok":
			last_snapshot = result.get("snapshot", {})
			# W11.6: a checkpoint serviced by the mission VM is persisted to the
			# autosave slot (deterministic tick count, no wall clock).
			maybe_autosave_checkpoint()
		# W3.3/W3.4: pose the player character from the phase-9 cursor
		# (advance per fixed tick + cursor->clip/seek mapping; presentation
		# only — never mutates simulation).
		_drive_player_animation()
		# W4.4: drive the canopy + flight HUD from the phase-12 flight
		# read-outs (presentation only — never mutates simulation).
		_drive_flight_visuals()
		# W5.5: minimal objective HUD from the phase-12 mission read-out.
		_drive_mission_hud()
		# W9.4: minimap frame from the snapshot (rotating raster, icons, arrow).
		_drive_minimap()
		# W5.6: command-state HUD placeholders (HUD flags, FMV label, status).
		_drive_command_state()
		# W6.2/W6.3: combat HUD, muzzle flash, weapon audio and destroyed swap.
		_drive_combat_state()
		# W7.4: mounted-gun muzzle/audio presentation from the vehicle read-out.
		_drive_mounted_gun()
		# W6.4: agent AI presentation (activity/facing/animation vocabulary).
		_drive_agent_ai()
		# W6.5/W6.6: projectile impacts and ragdoll pose read-outs.
		_drive_projectiles_and_ragdolls()
		# W8.3: water contact particles + splash audio from the water_fx block.
		_drive_water_fx()
		# W11.1: the FMV layer observes the same command state and advances on
		# the fixed tick (presentation only; finishes are reported, not fed).
		_drive_movie_layer()
	else:
		_update_mouse_capture()
	# W11.5: the mission outcome drives the complete/fail screen once.
	_update_mission_result()
	# W13.4: the periodic diagnostics dump (fixed-tick cadence, never wall
	# clock). Off unless --diagnostics enabled it.
	if (diagnostics_dump_enabled and diagnostics_dump_interval > 0
			and tick % diagnostics_dump_interval == 0):
		dump_diagnostics()


## Mouse capture policy (W0.4 frontend): CAPTURED while the session flow is
## "playing" and not paused, VISIBLE in every menu/flow state (the pause menu
## needs the pointer). Headless runs skip the write entirely (guard: mouse_mode
## has no headless meaning and the frontend is never under test there).
func _update_mouse_capture() -> void:
	if DisplayServer.get_name() == "headless":
		return
	if game_bridge == null:
		return
	var want: int = Input.MOUSE_MODE_VISIBLE
	if game_bridge.flow_state() == "playing" and not paused:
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
	_free_player_character()
	_free_hud()
	_free_flight_visuals()
	_free_mission_hud()
	_free_command_hud()
	_free_movie_layer()
	_free_loading_layer()
	_free_pause_menu()
	_free_save_load_menu()
	_free_frontend_menu()
	_reset_pause_state()
	transition_fade = null
	last_checkpoints_served = 0
	_free_sequence_visuals()
	_free_sky()
	_free_water()
	_free_vegetation()
	_free_particle_layer()
	_free_shadow_mask()
	_free_water_fx()
	hud_art = {}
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


## --- W2.3 sky/atmosphere + W2.4 water surface ---------------------------------

## Builds one Color from a report [r, g, b] array (alpha 1.0). Missing/short
## arrays yield white (defensive; the report is the single source and always
## carries full arrays).
func _color_from_report_array(values: Array) -> Color:
	if values.size() >= 3:
		return Color(float(values[0]), float(values[1]), float(values[2]), 1.0)
	return Color(1.0, 1.0, 1.0, 1.0)


## Builds one Vector3 from a report [x, y, z] array. Missing/short arrays
## yield zero (defensive).
func _vector3_from_report_array(values: Array) -> Vector3:
	if values.size() >= 3:
		return Vector3(float(values[0]), float(values[1]), float(values[2]))
	return Vector3.ZERO


## W2.3 sky/atmosphere (playability plan W2.3): builds the WorldEnvironment
## (ProceduralSkyMaterial + FOG_MODE_DEPTH fog + ambient) and the
## DirectionalLight3D from the native §5.10 constants via
## JCGameBridge.sky_setup_report() — the report is the single source (the
## constants, the fog landing, the sky colour mapping and the light basis all
## come from the pure seam; docs/decoding-reference.md §5.10, native). The
## Godot mapping is a built-in mapping (no new .gdshader): sky_top=zenith,
## sky_horizon=horizon/fog, ground_bottom=ground ambient, ground_horizon=
## fog*0.72 (§5.10 below-horizon rule); fog_depth_begin/end = the §5.10
## fog_start/fog_end (FOG_MODE_DEPTH); the light basis puts +Z along the
## unit to-sun direction (Godot's DirectionalLight3D emits along -Z, so the
## light travels sun -> scene). Sun disc/glow are NOT representable with
## Godot built-ins — the report's gaps list documents them (no shader edits).
## Guarded: without the extension the run keeps going (a bare CI checkout
## never needs the binary). Headless-safe (plain nodes). Main-thread only
## (node creation). Safe to call again (the previous sky is freed first).
func _create_sky() -> void:
	_free_sky()
	if not ClassDB.class_exists("JCGameBridge"):
		if debug_log != null:
			debug_log.info("sky skipped: JCGameBridge not registered")
		return
	var bridge := ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null:
		if debug_log != null:
			debug_log.warn("sky skipped: JCGameBridge instantiation failed")
		return
	var report: Dictionary = bridge.sky_setup_report()
	sky_report = report

	# The Environment: procedural sky + ambient + fog (all native mapping).
	# Godot 4.4 shape: Environment.sky is a Sky resource holding a sky
	# material (ProceduralSkyMaterial here — the built-in, no new .gdshader).
	var environment := Environment.new()
	environment.background_mode = Environment.BG_SKY
	var sky_resource := Sky.new()
	var sky_material := ProceduralSkyMaterial.new()
	var sky_mapping: Dictionary = report.get("sky_material", {})
	sky_material.sky_top_color = _color_from_report_array(sky_mapping.get("sky_top_color", []))
	sky_material.sky_horizon_color = _color_from_report_array(
		sky_mapping.get("sky_horizon_color", []))
	sky_material.ground_bottom_color = _color_from_report_array(
		sky_mapping.get("ground_bottom_color", []))
	sky_material.ground_horizon_color = _color_from_report_array(
		sky_mapping.get("ground_horizon_color", []))
	sky_resource.sky_material = sky_material
	environment.sky = sky_resource
	var ambient: Dictionary = report.get("ambient", {})
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = _color_from_report_array(ambient.get("color", []))
	var fog: Dictionary = report.get("fog", {})
	environment.fog_enabled = true
	environment.fog_mode = Environment.FOG_MODE_DEPTH
	environment.fog_depth_begin = float(fog.get("fog_start_m", 0.0))
	environment.fog_depth_end = float(fog.get("fog_end_m", 0.0))
	environment.fog_depth_curve = float(fog.get("godot_depth_curve", 1.0))
	environment.fog_light_color = _color_from_report_array(fog.get("fog_light_color", []))

	sky_environment = WorldEnvironment.new()
	sky_environment.name = SKY_ENVIRONMENT_NODE_NAME
	sky_environment.environment = environment
	add_child(sky_environment)

	# The DirectionalLight3D: the report's basis (+Z along the unit to-sun;
	# the node emits along -Z, so the light travels sun -> scene).
	var light_data: Dictionary = report.get("directional_light", {})
	var basis_data: Dictionary = light_data.get("basis", {})
	var basis := Basis(
		_vector3_from_report_array(basis_data.get("x", [])),
		_vector3_from_report_array(basis_data.get("y", [])),
		_vector3_from_report_array(basis_data.get("z", [])))
	sky_light = DirectionalLight3D.new()
	sky_light.name = SKY_LIGHT_NODE_NAME
	sky_light.light_energy = float(light_data.get("energy", 1.0))
	sky_light.light_color = _color_from_report_array(light_data.get("color", []))
	var light_parent: Node = world_3d if world_3d != null else self
	light_parent.add_child(sky_light)
	# Set the basis after parenting so a transformed parent chain cannot
	# rotate the emission: +Z is the unit to-sun direction, -Z the emission.
	sky_light.global_basis = basis

	if debug_log != null:
		debug_log.info("sky attached (fog %s..%s m, native §5.10; sun disc/glow gaps documented)" % [
			str(fog.get("fog_start_m", 0.0)), str(fog.get("fog_end_m", 0.0))
		])


## Frees the current sky (if any). Node.free() detaches a parented node
## first, so this is safe whether the nodes ride under World3D/the root or
## stay unparented (no scene). Guarded: without a sky this is a no-op.
func _free_sky() -> void:
	if sky_light != null:
		sky_light.free()
		sky_light = null
	if sky_environment != null:
		sky_environment.free()
		sky_environment = null
	sky_report = {}


## W2.4 water surface (playability plan W2.4): the water plane at the decoded
## water level (70) with the jc_water ShaderMaterial. The coverage rule
## (one fixed plane over the island + an ocean margin — the native simplest-
## correct rule; the §5.5 clipmap is the original runtime rule, deferred) and
## the material come from the pure seam (water_render_report /
## build_water_material; docs/decoding-reference.md §5.5). The t3 texture
## (record 2815089603) resolves from the archive through the bridge's
## water_detail_texture(); a miss/error stands the diagnostic checker in
## (labelled fallback, never fabricated). Reflection stays default off (the
## §5.5 verdict). Guarded: without the extension or a World3D node the run
## keeps going. Headless-safe. Main-thread only (node creation). Safe to call
## again (the previous surface is freed first).
func _create_water() -> void:
	_free_water()
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCMaterialBuilder"):
		if debug_log != null:
			debug_log.info("water skipped: JCGameBridge/JCMaterialBuilder not registered")
		return
	var bridge: RefCounted = game_bridge
	if bridge == null or not bridge.has_method("water_detail_texture"):
		bridge = ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null:
		if debug_log != null:
			debug_log.warn("water skipped: JCGameBridge instantiation failed")
		return
	var report: Dictionary = bridge.water_render_report()
	water_report = report

	# The t3 texture (record 2815089603): resolved or the checker stands in.
	var detail: Dictionary = {}
	var detail_missing := true
	if bridge.has_method("water_detail_texture"):
		detail = bridge.water_detail_texture()
		detail_missing = str(detail.get("disposition", "")) != "resolved"
	var detail_texture: Variant = detail.get("texture")

	var builder := ClassDB.instantiate("JCMaterialBuilder") as RefCounted
	if builder == null:
		if debug_log != null:
			debug_log.warn("water skipped: JCMaterialBuilder instantiation failed")
		return
	var built: Dictionary = builder.build_water_material(detail_texture, detail_missing)
	if built.get("built", false) != true:
		if debug_log != null:
			debug_log.warn("water material rejected: %s" % str(built.get("reason", "")))
		return
	if world_3d == null:
		if debug_log != null:
			debug_log.info("water material ready; no World3D node to attach")
			return

	# W14.12 (C1): the decoded clipmap is the runtime geometry. It needs the
	# attached terrain heightfield; without it the single fixed plane stays as
	# the labelled native fallback (extent/level single-sourced from the report).
	water_mesh_instance = MeshInstance3D.new()
	water_mesh_instance.name = WATER_SURFACE_NODE_NAME
	water_mesh_instance.material_override = built.get("material")
	var clip := _build_water_clipmap_mesh(bridge)
	if not clip.is_empty():
		water_mesh_instance.mesh = clip.get("mesh")
		water_mesh_instance.position = Vector3.ZERO
		water_geometry = "decoded_clipmap"
		water_mesh_instance.set_meta("water_geometry", "decoded_clipmap")
		var eye: Vector3 = _water_eye(float(water_clipmap_report.get("level_m", 70.0)))
		water_anchor = Vector2i(floori(eye.x / 32.0), floori(eye.z / 32.0))
	else:
		var coverage: Dictionary = report.get("scene_coverage", {})
		var extent: float = float(coverage.get("extent_m", 0.0))
		var plane := PlaneMesh.new()
		plane.size = Vector2(extent, extent)
		water_mesh_instance.mesh = plane
		water_mesh_instance.position = Vector3(0.0, float(coverage.get("level_m", 0.0)), 0.0)
		water_geometry = "single_plane_fallback"
		water_mesh_instance.set_meta("water_geometry", "single_plane_fallback")
	world_3d.add_child(water_mesh_instance)
	water_report["clipmap_live"] = water_clipmap_report
	water_report["water_geometry"] = water_geometry

	if debug_log != null:
		debug_log.info("water surface attached under World3D (%s, level %s m, tiles %s, triangles %s, t3 %s)" % [
			water_geometry, str(water_clipmap_report.get("level_m", 70.0)),
			str(water_clipmap_report.get("tile_count", 0)),
			str(water_clipmap_report.get("real_triangles", 0)),
			str(detail.get("disposition", "skipped")),
		])


## Frees the current water surface (if any). Guarded: without a surface this
## is a no-op.
func _free_water() -> void:
	if water_mesh_instance != null:
		water_mesh_instance.free()
		water_mesh_instance = null
	water_report = {}
	water_clipmap_report = {}
	water_anchor = Vector2i(2147483647, 2147483647)
	water_scene_origin_y = 0.0
	water_geometry = ""


## W14.12 (C1): the eye the clipmap follows (the rendered camera; the player
## rig before a camera exists; the world origin at the water level otherwise).
func _water_eye(level: float) -> Vector3:
	if camera != null:
		return camera.global_position
	if player_rig != null:
		return player_rig.global_position
	return Vector3(0.0, level, 0.0)


## W14.12 (C1): builds the decoded clipmap ArrayMesh from the bridge plan
## (JCGameBridge.water_clipmap_plan: the section 5.5 tile set + serpentine
## strip over the attached terrain heightfield). Returns {mesh, report} or an
## empty Dictionary when the terrain/bridge is unavailable (the caller keeps
## the labelled single-plane fallback). Guarded on every path; no wall clock.
func _build_water_clipmap_mesh(bridge: RefCounted) -> Dictionary:
	if bridge == null or not bridge.has_method("water_clipmap_plan"):
		return {}
	var coverage: Dictionary = water_report.get("scene_coverage", {})
	var level: float = float(coverage.get("level_m", 70.0))
	var eye: Vector3 = _water_eye(level)
	var plan: Dictionary = bridge.water_clipmap_plan(eye.x, eye.y, eye.z, level,
			water_scene_origin_y)
	water_clipmap_report = plan
	if str(plan.get("disposition", "")) != "ok":
		return {}
	var vertices: PackedVector3Array = plan.get("vertices", PackedVector3Array())
	var indices: PackedInt32Array = plan.get("indices", PackedInt32Array())
	if vertices.is_empty() or indices.is_empty():
		return {}
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	# Godot does not rasterize the indexed serpentine strip as a filled grid,
	# so expand the decoded strip to the equivalent triangle list here. Strip
	# parity keeps one winding (odd triangles swap their first two vertices);
	# the decoded strip is counter-clockwise seen from above in Godot's
	# right-handed Y-up space, so no extra flip is applied. Degenerate stitch
	# triangles are dropped. The decoded plan (tile set, vertices, triangle
	# count) is unchanged.
	var triangles := PackedInt32Array()
	for i in range(indices.size() - 2):
		var a: int = indices[i]
		var b: int = indices[i + 1]
		var c: int = indices[i + 2]
		if i % 2 == 1:
			var swap: int = a
			a = b
			b = swap
		if a == b or b == c or a == c:
			continue
		# Godot's front face is clockwise for triangle lists, the decoded
		# strip is counter-clockwise seen from above (the C++ census asserts
		# the +Y orientation), so emit each triangle reversed.
		triangles.push_back(a)
		triangles.push_back(c)
		triangles.push_back(b)
	arrays[Mesh.ARRAY_INDEX] = triangles
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	if mesh.get_surface_count() != 1:
		return {}
	return {"mesh": mesh, "report": plan}


## W14.12 (C1): recentres the clipmap when the eye crosses the decoded 32 m
## finest-cell boundary (never per frame: the tile set is stable inside a
## cell). `force` rebuilds once after a mission world (source origin) change.
func _update_water_clipmap(force: bool = false) -> void:
	if water_mesh_instance == null or game_bridge == null:
		return
	if water_geometry != "decoded_clipmap" and not force:
		return
	var coverage: Dictionary = water_report.get("scene_coverage", {})
	var level: float = float(coverage.get("level_m", 70.0))
	var eye: Vector3 = _water_eye(level)
	var anchor := Vector2i(floori(eye.x / 32.0), floori(eye.z / 32.0))
	if not force and anchor == water_anchor:
		return
	var clip := _build_water_clipmap_mesh(game_bridge)
	if clip.is_empty():
		return
	water_anchor = anchor
	water_geometry = "decoded_clipmap"
	water_mesh_instance.mesh = clip.get("mesh")
	water_mesh_instance.position = Vector3.ZERO
	water_mesh_instance.set_meta("water_geometry", "decoded_clipmap")
	water_report["clipmap_live"] = water_clipmap_report
	water_report["water_geometry"] = water_geometry


## --- W2.6: vegetation instancing (jc_vegetation_*) ------------------------

## Builds the vegetation layer under World3D from the bridge plan: the decoded
## tables/land-cover/heightfield drive the native scatter (6,000 trees at 7 m
## within 1,000 m, 1,485 grass at 4 m within 120 m), expanded to crossed card
## quads and instanced as one MultiMeshInstance3D per type. Distance
## visibility follows the plan's native LOD rules. Guarded on every path: no
## extension / no World3D / no content keeps the run going; a missing type or
## texture is skipped and reported, never fabricated.
func _create_vegetation() -> void:
	_free_vegetation()
	if game_bridge == null or world_3d == null:
		if debug_log != null:
			debug_log.info("vegetation skipped: no bridge or World3D")
		return
	if not game_bridge.has_method("vegetation_plan_report"):
		if debug_log != null:
			debug_log.info("vegetation skipped: bridge has no vegetation_plan_report")
		return
	var anchor := Vector3.ZERO
	if player_rig != null:
		anchor = player_rig.global_position
	elif camera != null:
		anchor = camera.global_position
	var plan: Dictionary = game_bridge.vegetation_plan_report(anchor.x, anchor.z)
	if String(plan.get("disposition", "")) != "ok":
		if debug_log != null:
			debug_log.warn("vegetation plan rejected: %s" % str(plan.get("error", {})))
		return
	var atlases: Dictionary = _resolve_vegetation_atlases(plan)
	var provider := func(kind: String, _type_name: String) -> Texture2D:
		var texture: Variant = atlases.get(kind)
		return texture if texture is Texture2D else null
	vegetation_layer = JCVegetationLayer.new()
	vegetation_layer.name = VEGETATION_LAYER_NODE_NAME
	world_3d.add_child(vegetation_layer)
	vegetation_report = vegetation_layer.build_from_plan(plan, provider)
	if debug_log != null:
		debug_log.info("vegetation attached under World3D (types %s, instances %s, fallbacks %s, hash %s)" % [
			str(vegetation_report.get("built_types", 0)),
			str(vegetation_report.get("instances", 0)),
			str(vegetation_report.get("material_fallbacks", 0)),
			str(vegetation_report.get("hash", 0)),
		])


## Frees the vegetation layer (if any). Guarded: no layer is a no-op.
func _free_vegetation() -> void:
	if vegetation_layer != null:
		vegetation_layer.clear()
		vegetation_layer.free()
		vegetation_layer = null
	vegetation_report = {}


## Resolves the TreePoint and grass atlas textures from the content service
## through the shared texture bridge. A miss leaves the kind absent and the
## layer's diagnostic checker stands in (labelled fallback).
func _resolve_vegetation_atlases(plan: Dictionary) -> Dictionary:
	var atlases: Dictionary = {}
	var textures: Dictionary = plan.get("textures", {})
	var tree_point: Dictionary = textures.get("tree_point", {})
	if bool(tree_point.get("resolved", false)) and game_bridge.has_method("content_resolve_record"):
		atlases["tree_point"] = _vegetation_texture_from_bytes(
			game_bridge.content_resolve_record(int(tree_point.get("record_id", 0))), "TreePoint.dds")
	var grass: Dictionary = textures.get("grass", {})
	if bool(grass.get("resolved", false)) and game_bridge.has_method("content_resolve_sarc_entry"):
		atlases["grass"] = _vegetation_texture_from_bytes(
			game_bridge.content_resolve_sarc_entry(int(grass.get("record_id", 0)),
				String(grass.get("entry", "grass.dds"))), "grass.dds")
	return atlases


## Decodes one DDS payload into an ImageTexture (level 0 only; the documented
## approximation shared with texture_material.gd). Null on any failure.
func _vegetation_texture_from_bytes(bytes: PackedByteArray, label: String) -> Texture2D:
	if bytes.is_empty() or not ClassDB.class_exists("JCTextureBridge"):
		return null
	var bridge: Object = ClassDB.instantiate("JCTextureBridge")
	if bridge == null:
		return null
	var decoded: Dictionary = bridge.decode_image_bytes(bytes, label)
	if String(decoded.get("disposition", "")) != "ok":
		return null
	var levels: Array = decoded.get("levels", [])
	if levels.is_empty():
		return null
	return bridge.texture_from_rgba8_level(levels[0], int(decoded.get("width", 0)),
		int(decoded.get("height", 0)))


## --- W2.7: particles/decals (jc_emissive/jc_decal) -------------------------

## The particle plan is scanned with its effect documents (the scan reads only
## the ~24 MiB 512..65536-byte non-SARC band of pc*.arc, so start-up stays
## cheap) so decoded document curves replace the native fallbacks.
const PARTICLE_SCAN_DOCUMENTS: bool = true
const PARTICLE_LAYER_NODE_NAME: String = "ParticleLayer"
## The W2.7 layer (hidden templates + event one-shots). Null without the
## extension / World3D - every consumer null-checks.
var particle_layer: Node3D = null
## The full particle_plan_report() Dictionary and the layer build report.
var particle_plan: Dictionary = {}
var particle_report: Dictionary = {}
var _particle_texture_provider: Callable = Callable()


## Builds the particle/effect layer under World3D from the bridge plan:
## particles.bl catalog + effect documents -> decoded billboard parameters,
## atlas joins and the seven native procedural fallbacks. Guarded on every
## path: no extension / no World3D / no content keeps the run going; a missing
## atlas texture keeps the layer's labelled fallback, never fabricated art.
func _create_particle_layer() -> void:
	_free_particle_layer()
	if game_bridge == null or world_3d == null:
		return
	if not game_bridge.has_method("particle_plan_report"):
		return
	var plan: Dictionary = game_bridge.particle_plan_report(PARTICLE_SCAN_DOCUMENTS)
	if String(plan.get("disposition", "")) != "ok":
		if debug_log != null:
			debug_log.warn("particle plan rejected: %s" % str(plan.get("error", {})))
		return
	particle_plan = plan
	var atlas_records: Dictionary = {}
	for row: Variant in plan.get("atlases", []):
		var atlas: Dictionary = row
		atlas_records[String(atlas.get("name", "")).to_lower()] = int(atlas.get("record_id", 0))
	_particle_texture_provider = func(_kind: String, texture_name: String) -> Texture2D:
		var key := texture_name.replace("\\", "/").get_file().to_lower()
		var record := int(atlas_records.get(key, 0))
		if record == 0 or not game_bridge.has_method("particle_atlas_texture"):
			return null
		var resolved: Dictionary = game_bridge.particle_atlas_texture(record, texture_name)
		var texture: Variant = resolved.get("texture", null)
		return texture if texture is Texture2D else null
	particle_layer = JCParticleLayer.new()
	particle_layer.name = PARTICLE_LAYER_NODE_NAME
	world_3d.add_child(particle_layer)
	particle_report = particle_layer.build_from_plan(plan, _particle_texture_provider)
	if debug_log != null:
		debug_log.info("particles attached under World3D (behaviours %s, decals %s, missing textures %s, hash %s)" % [
			str(particle_report.get("behaviours", 0)),
			str(particle_report.get("decals", 0)),
			str(particle_report.get("missing_textures", 0)),
			str(particle_report.get("hash", 0)),
		])


## Frees the particle layer (if any). Guarded: no layer is a no-op.
func _free_particle_layer() -> void:
	if particle_layer != null:
		particle_layer.clear()
		particle_layer.free()
		particle_layer = null
	particle_plan = {}
	particle_report = {}
	_particle_texture_provider = Callable()


## Spawns one particle event at a world position. Returns the emitter or null
## (headless / no layer / unknown event): a bounded, labelled skip.
func spawn_particle_event(event_name: String, position: Vector3) -> Node3D:
	if particle_layer == null or not is_instance_valid(particle_layer):
		return null
	if not particle_layer.has_method("spawn_event"):
		return null
	return particle_layer.spawn_event(event_name, position, _particle_texture_provider)


## --- W2.5: projected shadow mask (jc_shadow_mask) ---------------------------

## Builds the projected shadow-mask pass and its HUD composite:
##   - a 1024^2 SubViewport named ShadowMaskViewport with its OWN World3D,
##     MSAA off and a BG_COLOR Environment cleared white (§5.6 white clear) -
##     the decoded target;
##   - an orthographic Camera3D (ShadowLightCamera) oriented by the §5.6 light
##     basis (+Z = c13 to-sun; Godot looks along -Z) with the decoded extents
##     mapped onto `size`/near/far (the pure plan pins them);
##   - a caster root (ShadowCasters) holding the real world-assembly
##     instances, agent and vehicle actors for the followed 64 m cell (C2),
##     drawn with the jc_shadow_mask coverage override material and squeezed
##     along the light x axis so the square engine projection matches the
##     decoded 238.941 x 286.699 m box; the labelled placeholder proxies are
##     the fallback when no mission world exists;
##   - a HUD TextureRect (ShadowOverlay) showing the mask with a multiply
##     CanvasItemMaterial (the A/B composite; jc_shadow_mask itself is
##     caster-side only and declares no sampler).
## A/B: `shadow_enabled` is false by default (§5.6: square mask is opt-in);
## set_shadow_enabled() flips it. The box follows the gameplay camera in
## _update_shadow_mask() every rendered frame.
## Guarded: without the extension, the shader, World3D or HudLayer the run
## keeps going. Headless-safe: a dummy renderer produces empty mask pixels,
## never a crash. Main-thread node creation. Safe to call again.
func _create_shadow_mask() -> void:
	_free_shadow_mask()
	if not ClassDB.class_exists("JCGameBridge") or not ClassDB.class_exists("JCMaterialBuilder"):
		if debug_log != null:
			debug_log.info("shadow mask skipped: JCGameBridge/JCMaterialBuilder not registered")
		return
	if world_3d == null:
		if debug_log != null:
			debug_log.info("shadow mask skipped: no World3D node")
		return
	var bridge: RefCounted = game_bridge
	if bridge == null:
		bridge = ClassDB.instantiate("JCGameBridge") as RefCounted
	if bridge == null or not bridge.has_method("shadow_render_report"):
		if debug_log != null:
			debug_log.info("shadow mask skipped: JCGameBridge has no shadow report")
		return
	shadow_report = bridge.shadow_render_report()

	var builder := ClassDB.instantiate("JCMaterialBuilder") as RefCounted
	if builder == null:
		if debug_log != null:
			debug_log.warn("shadow mask skipped: JCMaterialBuilder instantiation failed")
		return
	var built: Dictionary = builder.build_shadow_mask_material(false)
	if built.get("built", false) != true:
		if debug_log != null:
			debug_log.warn("shadow material rejected: %s" % str(built.get("reason", "")))
		return
	shadow_material = built.get("material") as ShaderMaterial

	# The decoded target: 1024^2 X8R8G8B8 -> a 1024^2 RGBA8 SubViewport.
	var target: Dictionary = shadow_report.get("target", {})
	var mask_size := Vector2i(int(target.get("width", 1024)), int(target.get("height", 1024)))
	shadow_viewport = SubViewport.new()
	shadow_viewport.name = SHADOW_VIEWPORT_NODE_NAME
	shadow_viewport.size = mask_size
	shadow_viewport.own_world_3d = true
	shadow_viewport.transparent_bg = false
	shadow_viewport.msaa_3d = Viewport.MSAA_DISABLED
	# The decoded X8R8G8B8 target maps to the default 8-bit RGBA8 target (the X
	# channel has no D3D meaning; Godot maps it to alpha = 1) - keep the
	# non-HDR 8-bit path explicit.
	shadow_viewport.use_hdr_2d = false
	shadow_viewport.render_target_update_mode = (
		SubViewport.UPDATE_ALWAYS if shadow_enabled else SubViewport.UPDATE_DISABLED)
	add_child(shadow_viewport)

	# White clear (§5.6): a BG_COLOR Environment over the mask world. No
	# ambient light: the coverage material is unshaded.
	var clear_environment := Environment.new()
	clear_environment.background_mode = Environment.BG_COLOR
	clear_environment.background_color = Color(1.0, 1.0, 1.0, 1.0)
	clear_environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	var clear_node := WorldEnvironment.new()
	clear_node.name = "ShadowClear"
	clear_node.environment = clear_environment
	shadow_viewport.add_child(clear_node)

	# The light camera: decoded extents mapped onto the native Camera3D.
	var light: Dictionary = shadow_report.get("light", {})
	var basis_data: Dictionary = light.get("basis", {})
	var light_basis := Basis(
		_vector3_from_report_array(basis_data.get("x", [])),
		_vector3_from_report_array(basis_data.get("y", [])),
		_vector3_from_report_array(basis_data.get("z", [])))
	var projection: Dictionary = shadow_report.get("projection", {})
	shadow_camera = Camera3D.new()
	shadow_camera.name = SHADOW_CAMERA_NODE_NAME
	shadow_camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	shadow_camera.size = float(projection.get("ortho_size_m", 286.699))
	shadow_camera.near = float(projection.get("near_m", 1.0))
	shadow_camera.far = float(projection.get("far_m", 396.265))
	shadow_camera.current = true
	shadow_viewport.add_child(shadow_camera)
	# Set the basis after parenting: +Z is the unit to-sun, -Z the emission.
	shadow_camera.global_basis = light_basis

	var follow: Dictionary = shadow_report.get("follow", {})
	shadow_centre = _vector3_from_report_array(follow.get("captured_centre", []))
	shadow_camera.global_position = _shadow_camera_position(shadow_centre)

	# The caster root: real world-assembly/actor casters (or the labelled
	# placeholder fallback) with the coverage override.
	shadow_caster_root = Node3D.new()
	shadow_caster_root.name = SHADOW_CASTER_ROOT_NODE_NAME
	shadow_viewport.add_child(shadow_caster_root)
	# The u-axis squeeze: the engine's square projection covers equal x/y
	# extents (native), the decoded box is 238.941 x 286.699 m. Scaling the
	# caster root along the light x axis by half_width/half_height reproduces
	# the decoded non-uniform projection.
	var squeeze := _shadow_squeeze_basis()
	shadow_caster_root.global_transform = Transform3D(squeeze, shadow_centre)
	_rebuild_shadow_casters()

	# The HUD composite (A/B): the mask multiplied over the screen. The
	# jc_shadow_mask shader cannot do this itself (caster-side, no sampler),
	# so the overlay uses a built-in multiply CanvasItemMaterial and the
	# ShaderMaterial stays on the casters.
	if hud_layer != null:
		shadow_overlay = TextureRect.new()
		shadow_overlay.name = SHADOW_OVERLAY_NODE_NAME
		shadow_overlay.texture = shadow_viewport.get_texture()
		shadow_overlay.set_anchors_preset(Control.PRESET_FULL_RECT)
		shadow_overlay.mouse_filter = Control.MOUSE_FILTER_IGNORE
		shadow_overlay.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
		shadow_overlay.stretch_mode = TextureRect.STRETCH_SCALE
		var composite := CanvasItemMaterial.new()
		composite.blend_mode = CanvasItemMaterial.BLEND_MODE_MUL
		shadow_overlay.material = composite
		shadow_overlay.modulate = Color(1.0, 1.0, 1.0, 0.6)
		hud_layer.add_child(shadow_overlay)
		hud_layer.move_child(shadow_overlay, 0)
		shadow_overlay.visible = shadow_enabled

	if debug_log != null:
		debug_log.info("shadow mask attached (%s^2 %s, %d casters, %d m cells, A/B %s)" % [
			str(mask_size.x), str(target.get("format", "")),
			int(shadow_report.get("casters", {}).get("captured_writers", {}).get("total", 0)),
			int(follow.get("cell_size_m", 0)), "on" if shadow_enabled else "off"
		])
	# A settings profile can enable the A/B switch before the nodes exist;
	# re-apply it now that they do.
	if shadow_enabled:
		set_shadow_enabled(true)


## The native u-axis squeeze basis: light rotation * scale(half_width/
## half_height, 1, 1) * rotation^T. Reproduces the decoded non-uniform box on
## the engine's square orthographic projection (§5.6 mapping, native).
func _shadow_squeeze_basis() -> Basis:
	var light: Dictionary = shadow_report.get("light", {})
	var basis_data: Dictionary = light.get("basis", {})
	var rotation := Basis(
		_vector3_from_report_array(basis_data.get("x", [])),
		_vector3_from_report_array(basis_data.get("y", [])),
		_vector3_from_report_array(basis_data.get("z", [])))
	var aspect: float = float(
		shadow_report.get("projection", {}).get("ortho_aspect", 1.0))
	return rotation * Basis.from_scale(Vector3(aspect, 1.0, 1.0)) * rotation.transposed()


## The node the real casters come from: the mission world root when a mission is
## assembled (WorldInstance_* meshes, realized agent/vehicle actors), else the
## World3D node (no-mission runs keep the placeholder fallback).
func _shadow_caster_source_root() -> Node:
	if mission_world_root != null and is_instance_valid(mission_world_root):
		return mission_world_root
	return world_3d


## C2: rebuilds the mask casters from the real world-assembly instances, agents
## and vehicles for the current 64 m follow cell (JCShadowCasterSet.collect).
## The labelled placeholder proxies remain only when no mission world exists;
## an assembled world with no caster in the cell stays empty (never fabricated).
## Presentation only: it records the bridge simulation hash before/after and
## never steps or mutates the simulation. Returns the caster report.
func _rebuild_shadow_casters() -> Dictionary:
	if shadow_caster_root == null or shadow_material == null:
		return {}
	var bridge: RefCounted = game_bridge
	var before: int = -1
	if bridge != null and bridge.has_method("state_hash"):
		before = int(bridge.state_hash())
	for child: Node in shadow_caster_root.get_children():
		child.free()
	var collection: Dictionary = JCShadowCasterSet.collect(
		_shadow_caster_source_root(), shadow_centre,
		shadow_report.get("receiver", {}))
	var rows: Array = collection.get("rows", [])
	var mission_world: bool = mission_world_root != null and is_instance_valid(mission_world_root)
	if rows.is_empty() and not mission_world:
		# The labelled fallback exists only when no mission world was
		# assembled: an empty real world stays empty (never fabricated).
		_build_shadow_placeholder_casters()
	elif not rows.is_empty():
		for index: int in range(rows.size()):
			var row: Dictionary = rows[index]
			var caster := MeshInstance3D.new()
			caster.name = "Caster_%s_%04d" % [str(row.get("kind", "")), index]
			caster.mesh = row.get("mesh") as Mesh
			caster.material_override = shadow_material
			caster.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
			caster.transform = row.get("local_transform", Transform3D())
			shadow_caster_root.add_child(caster)
	var after: int = -1
	if bridge != null and bridge.has_method("state_hash"):
		after = int(bridge.state_hash())
	var cell := Vector2i(floori(shadow_centre.x / 64.0), floori(shadow_centre.z / 64.0))
	shadow_caster_report = {
		"provenance": "native",
		"source_provenance": "decoded",
		"real": not rows.is_empty(),
		"fallback_placeholder": rows.is_empty() and not mission_world,
		"empty": rows.is_empty(),
		"total": int(collection.get("total", 0)),
		"counts": collection.get("counts", {}),
		"considered": int(collection.get("considered", 0)),
		"culled": int(collection.get("culled", 0)),
		"frustum_slack_m": float(collection.get("slack_m", 1.0)),
		"plan_hash": int(collection.get("hash", 0)),
		"cell": [cell.x, cell.y],
		"cell_centre": [shadow_centre.x, shadow_centre.y, shadow_centre.z],
		"cell_size_m": float(shadow_report.get("follow", {}).get("cell_size_m", 64.0)),
		"simulation_hash_before": before,
		"simulation_hash_after": after,
		"simulation_hash_unchanged": before == after,
		"note": ("caster sources are decoded world instances/actors; the "
			+ "classification, light-frustum cull (1 m slack) and squeeze "
			+ "composition are native wiring (§5.6)"),
	}
	return shadow_caster_report


## W2.5 placeholder caster proxies (the labelled fallback when no mission world
## exists): one mesh per decoded caster kind (§5.6 player, canopy, vegetation
## scatter, agents, vehicles) plus one white writer (the captured 41 white
## draws). NATIVE placeholders - never presented as the captured casters.
func _build_shadow_placeholder_casters() -> void:
	if shadow_caster_root == null or shadow_material == null:
		return
	var box := BoxMesh.new()
	box.size = Vector3(2.0, 2.0, 2.0)
	var agent_box := BoxMesh.new()
	agent_box.size = Vector3(0.8, 1.8, 0.8)
	var canopy := QuadMesh.new()
	canopy.size = Vector2(6.0, 4.0)
	var vegetation := CylinderMesh.new()
	vegetation.top_radius = 1.2
	vegetation.bottom_radius = 1.5
	vegetation.height = 5.0
	var specs: Array = [
		["player_proxy", box, Vector3(-12.0, 0.0, 0.0)],
		["canopy_proxy", canopy, Vector3(12.0, 0.0, 0.0)],
		["vegetation_proxy", vegetation, Vector3(0.0, 0.0, -12.0)],
		["agent_proxy", agent_box, Vector3(0.0, 0.0, 12.0)],
		["vehicle_proxy", box, Vector3(0.0, 0.0, 0.0)],
	]
	for spec: Array in specs:
		var instance := MeshInstance3D.new()
		instance.name = String(spec[0])
		instance.mesh = spec[1]
		instance.material_override = shadow_material
		instance.position = spec[2]
		instance.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		shadow_caster_root.add_child(instance)
	# One white writer (§5.6: 41 white point-instanced draws). Over the white
	# clear it is a no-op by design; it exercises the coverage_color white path.
	if ClassDB.class_exists("JCMaterialBuilder"):
		var builder := ClassDB.instantiate("JCMaterialBuilder") as RefCounted
		if builder != null:
			var white_built: Dictionary = builder.build_shadow_mask_material(true)
			var white_material: Variant = white_built.get("material")
			if white_material is ShaderMaterial:
				var white_instance := MeshInstance3D.new()
				white_instance.name = "white_writer_proxy"
				var white_box := BoxMesh.new()
				white_box.size = Vector3(1.0, 1.0, 1.0)
				white_instance.mesh = white_box
				white_instance.material_override = white_material
				white_instance.position = Vector3(20.0, 0.0, 0.0)
				white_instance.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
				shadow_caster_root.add_child(white_instance)


## The light-camera position for a box centre: centre + to_sun * eye_distance
## (half the decoded depth). Reads the built report only.
func _shadow_camera_position(centre: Vector3) -> Vector3:
	var to_sun := _vector3_from_report_array(
		shadow_report.get("light", {}).get("to_sun", [])).normalized()
	var distance: float = float(shadow_report.get("projection", {}).get("eye_distance_m", 0.0))
	return centre + to_sun * distance


## W2.5: per-rendered-frame follow update. Snaps the mask box to the decoded
## 64 m cells from the gameplay camera eye (the bridge is the single source of
## the rule) and moves the light camera + caster root. On a cell change the
## casters are re-collected for the new centre (C2). Presentation only - it
## never mutates simulation state. No-op while disabled, before the nodes
## exist, or without a gameplay camera.
func _update_shadow_mask(force_rebuild: bool = false) -> void:
	if not shadow_enabled or shadow_camera == null or camera == null:
		return
	if game_bridge == null or not game_bridge.has_method("shadow_follow_centre"):
		return
	var eye: Vector3 = camera.global_position
	var centre: Vector3 = game_bridge.shadow_follow_centre(eye)
	var moved: bool = not centre.is_equal_approx(shadow_centre)
	if moved:
		shadow_centre = centre
		shadow_camera.global_position = _shadow_camera_position(centre)
		if shadow_caster_root != null:
			shadow_caster_root.global_position = centre
	if moved or force_rebuild:
		_rebuild_shadow_casters()


## W2.5 A/B toggle: the square mask is opt-in (§5.6). Off stops the mask
## render and hides the overlay; on renders it every frame. Enabling rebuilds
## the real casters for the current follow cell (C2).
func set_shadow_enabled(enabled: bool) -> void:
	shadow_enabled = enabled
	if shadow_viewport != null:
		shadow_viewport.render_target_update_mode = (
			SubViewport.UPDATE_ALWAYS if enabled else SubViewport.UPDATE_DISABLED)
	if shadow_overlay != null:
		shadow_overlay.visible = enabled
	if enabled:
		_update_shadow_mask(true)


## The rendered mask texture (for the terrain-detail overlay's shadow_mask
## sampler), or null while the pass does not exist.
func shadow_mask_texture() -> Texture2D:
	if shadow_viewport == null:
		return null
	return shadow_viewport.get_texture()


## Frees the shadow-mask pass and its overlay (if any). Guarded: no-op
## without the nodes.
func _free_shadow_mask() -> void:
	if shadow_overlay != null and is_instance_valid(shadow_overlay):
		shadow_overlay.free()
	shadow_overlay = null
	if shadow_viewport != null and is_instance_valid(shadow_viewport):
		shadow_viewport.free()
	shadow_viewport = null
	shadow_camera = null
	shadow_caster_root = null
	shadow_caster_report = {}
	shadow_material = null
	shadow_report = {}
	shadow_centre = Vector3.ZERO


## --- W3.3/W3.4: player character on the rig + animation driver -------------

## Builds the player character under PlayerRig through
## JCCharacterBridge.build_character. Resolution order (guarded on every
## path; a failure keeps the rig's existing empty structure — headless-safe,
## never a crash):
##   1. Rico body hunt: rico_pc.skl (archive record 0x1a769b65 — raw pc.tab
##      record, NOT name-resolvable) paired with a name-resolvable Rico
##      skinned .rbm candidate. W3.2's corpus work located no Rico body
##      reference, so the candidates below are the documented quick probes.
##   2. Stand-in: the W3.2-verified pair KC_001.skl (record 0x35e3e18b) +
##      kc_003_lod1.rbm + the shipped locomotion clips (mhstd / wk_fwd /
##      sprnt_fwd), LABELLED: "player visual stand-in until the Rico body
##      reference resolves".
##   3. Weapon socket: BoneAttachment3D on the rig's hand bone
##      (_weapon_socket_bone) — socket seam only (the weapon attaches in
##      W6.4/W7).
## Callers may pass explicit bytes (tests / the smoke): skl_bytes + rbm_bytes
## + clips override resolution entirely (labelled "explicit bytes").
func build_player_character(skl_bytes: PackedByteArray = PackedByteArray(),
		clips: Array = [], rbm_bytes: PackedByteArray = PackedByteArray()) -> Dictionary:
	player_character_report = {}
	if player_rig == null:
		return {"disposition": "skipped", "reason": "no PlayerRig node"}
	if not ClassDB.class_exists("JCCharacterBridge"):
		return {"disposition": "skipped", "reason": "JCCharacterBridge not registered"}
	character_bridge = ClassDB.instantiate("JCCharacterBridge") as RefCounted
	if character_bridge == null:
		return {"disposition": "skipped", "reason": "JCCharacterBridge instantiate failed"}

	var resolved_skl := skl_bytes
	var resolved_clips: Array = clips
	var resolved_rbm := rbm_bytes
	var pair_source := "explicit bytes (synthetic/tests)"
	if resolved_skl.is_empty():
		# The resolution path needs the content service; without it the build
		# is a labelled skip (the rig keeps its empty structure).
		if game_bridge == null or not game_bridge.content_ready():
			return {"disposition": "skipped", "reason": "no character bytes (no bridge/content)"}
		var pair := _resolve_player_character_bytes()
		resolved_skl = pair.get("skl", PackedByteArray())
		resolved_clips = pair.get("clips", [])
		resolved_rbm = pair.get("rbm", PackedByteArray())
		pair_source = str(pair.get("source", ""))
	if resolved_skl.is_empty():
		return {"disposition": "skipped", "reason": "no character bytes (no content / no corpus)"}

	var flight_clip_fallback := false
	var built: Dictionary = character_bridge.build_character(resolved_skl, resolved_clips, resolved_rbm)
	if built.get("disposition", "") != "ok":
		# W4.5: one malformed flight clip must not take the whole character
		# down — retry with the non-flight clips only, labelled (a skipped
		# flight animation is presentation; a missing body is not).
		var without_flight: Array = []
		for entry: Variant in resolved_clips:
			if entry is Dictionary:
				var entry_name := str((entry as Dictionary).get("name", ""))
				if not FLIGHT_CLIP_NAMES.has(entry_name):
					without_flight.append(entry)
		if without_flight.size() != resolved_clips.size():
			var retried: Dictionary = character_bridge.build_character(resolved_skl, without_flight, resolved_rbm)
			if retried.get("disposition", "") == "ok":
				if debug_log != null:
					debug_log.warn("player character rebuilt without the flight clips "
							+ "(a flight clip parse rejected the combined build)")
				built = retried
				flight_clip_fallback = true
	if built.get("disposition", "") != "ok":
		var error: Dictionary = built.get("error", {})
		if debug_log != null:
			debug_log.warn("player character build rejected: %s" % str(error))
		return {"disposition": "error", "error": error}
	var skeleton: Skeleton3D = built.get("skeleton") as Skeleton3D
	if skeleton == null:
		return {"disposition": "error", "error": {"reason": "build ok but no skeleton"}}
	player_character = skeleton
	skeleton.name = "PlayerCharacter"
	player_rig.add_child(skeleton)
	_apply_flight_loop_policy(built.get("player") as AnimationPlayer)
	player_character_report = built.get("report", {})
	player_character_report["resolution"] = (
		"explicit bytes (synthetic/tests)" if not skl_bytes.is_empty()
		else str(pair_source)
	)
	if flight_clip_fallback:
		player_character_report["flight_clip_fallback"] = (
			"flight clips dropped: a flight clip parse rejected the combined build")
	_weapon_socket_attach()
	if debug_log != null:
		debug_log.info("player character attached (%s)" % str(player_character_report.get("resolution", "")))
	return {"disposition": "ok", "report": player_character_report}


## The quick Rico-body probes (W3.4: "if a Rico body .lod/.rbm reference is
## findable, resolve it; else stand-in"). Name-resolvable candidates only;
## a miss is the documented stand-in path, not an error.
const RICO_BODY_CANDIDATES: Array[String] = [
	"rico_pc_lod1.rbm", "rico_lod1.rbm", "rico_body.rbm", "rico.rbm",
]


## Resolves the player character bytes: Rico pair when a probe hits, else the
## labelled KC_001.skl + kc_003_lod1.rbm + locomotion clips stand-in. Returns
## {skl, clips, rbm} (any field empty = unresolved).
func _resolve_player_character_bytes() -> Dictionary:
	# Rico probe 1: the rico_pc.skl RECORD (raw pc.tab record id, never
	# name-resolvable — docs decoding-reference section 3.1).
	var rico_skl: PackedByteArray = PackedByteArray()
	if game_bridge.has_method("content_resolve_record"):
		rico_skl = game_bridge.content_resolve_record(0x1a769b65)
	if not rico_skl.is_empty():
		for candidate: String in RICO_BODY_CANDIDATES:
			var body: PackedByteArray = game_bridge.content_resolve(candidate)
			if not body.is_empty():
				return {"skl": rico_skl, "clips": _flight_clip_bytes(), "rbm": body,
					"source": "rico_pc.skl (record 0x1a769b65) + %s" % candidate}
	# Stand-in: the W3.2-verified pair (KC_001.skl is ALSO a raw pc.tab
	# record — 0x35e3e18b; the rbm + clips resolve by name).
	var standin_skl: PackedByteArray = PackedByteArray()
	if game_bridge.has_method("content_resolve_record"):
		standin_skl = game_bridge.content_resolve_record(0x35e3e18b)
	var standin_rbm: PackedByteArray = game_bridge.content_resolve("kc_003_lod1.rbm")
	if standin_skl.is_empty() or standin_rbm.is_empty():
		return {}
	var clips: Array = []
	for clip_name: String in ["mhstd", "wk_fwd", "sprnt_fwd"]:
		var clip_bytes: PackedByteArray = game_bridge.content_resolve(clip_name + ".anim")
		if not clip_bytes.is_empty():
			clips.append({"name": clip_name, "bytes": clip_bytes})
	clips.append_array(_flight_clip_bytes())
	return {"skl": standin_skl, "clips": clips, "rbm": standin_rbm,
		"source": "player visual stand-in until the Rico body reference resolves "
		+ "(KC_001.skl record 0x35e3e18b + kc_003_lod1.rbm)"}


## The W4.5 flight clip bytes (LABELLED native playback wiring): the 12 decoded
## census clip names resolved from the clip SARC record 3684687211 via
## content_resolve_sarc_entry("<name>.anim"). A miss is dropped (the driver
## labels an unresolved clip at playback time); never a crash. Returns
## [{name, bytes}] pairs for build_character. Empty without the bridge/content.
func _flight_clip_bytes() -> Array:
	var resolved: Array = []
	if game_bridge == null or not game_bridge.has_method("content_resolve_sarc_entry"):
		return resolved
	if not game_bridge.content_ready():
		return resolved
	for clip_name: String in FLIGHT_CLIP_NAMES:
		var clip_bytes: PackedByteArray = game_bridge.content_resolve_sarc_entry(
				FLIGHT_CLIP_SARC_RECORD_ID, clip_name + ".anim")
		if not clip_bytes.is_empty():
			resolved.append({"name": clip_name, "bytes": clip_bytes})
	return resolved


## The hand bone for the weapon socket: the rig's named attach bone when
## present (the shipped rigs expose attach_right — Rico slot 21 / stand-in
## slot 21), else right_wrist, else bone 0 with a labelled native fallback.
## Provenance: decoded bone names (SKL verbatim); the fallback order is
## native. W6.4/W7 attach the weapon to this socket.
const WEAPON_SOCKET_NODE_NAME: String = "WeaponSocket"


func _weapon_socket_attach() -> void:
	if player_character == null:
		return
	var bone_name := _weapon_socket_bone(player_character)
	if bone_name.is_empty():
		if debug_log != null:
			debug_log.info("weapon socket skipped: no bone on the player rig")
		return
	var socket := BoneAttachment3D.new()
	socket.name = WEAPON_SOCKET_NODE_NAME
	player_character.add_child(socket)
	socket.bone_name = bone_name
	weapon_socket = socket
	player_character_report["weapon_socket_bone"] = bone_name
	player_character_report["weapon_socket_label"] = (
		"weapon attach socket; the weapon mesh attaches in W6.4/W7"
	)


## The weapon-socket bone name: the first present candidate (attach_right is
## the shipped weapon attach bone on both the Rico and stand-in rigs), else
## "" (no socket — never fabricated on a bone-less rig).
func _weapon_socket_bone(skeleton: Skeleton3D) -> String:
	for candidate: String in ["attach_right", "right_wrist"]:
		if skeleton.find_bone(candidate) >= 0:
			return candidate
	return ""


## Frees the player character + socket (shutdown / re-build). The skeleton
## owns the AnimationPlayer + skinned mesh (build_character contract), so
## freeing it frees the whole character.
func _free_player_character() -> void:
	weapon_socket = null
	player_character = null
	player_character_report = {}
	_applied_anim_state = -1
	_applied_flight_clip = ""
	_flight_clip_skip_noted = false
	if character_bridge != null:
		character_bridge = null


## The W3.3 animation driver: reads the snapshot's anim cursor (the sim's
## JcAnimCursor; snapshot["anim"] = {state, state_name, time_in_state, tick})
## and hands it to apply_anim_cursor. Presentation only — never mutates
## simulation. Guarded: without a character or an anim field this is a no-op.
func _drive_player_animation() -> void:
	if character_bridge == null or player_character == null:
		return
	var anim: Variant = last_snapshot.get("anim", null)
	if anim is Dictionary:
		apply_anim_cursor(anim)


## Applies one anim-cursor Dictionary ({state, time_in_state, ...} — the
## snapshot["anim"] shape) to the player character. Contract:
##   - a state change plays the state's clip (restart),
##   - the call advances the cached player by FIXED_DT (the W3.2 contract),
##   - then seeks the playback to the cursor's time wrapped into the clip
##     duration — the final pose IS the cursor time (deterministic; two
##     identical runs end at identical playback positions).
## Labelled native (JCAnimState.STATE_CLIPS) until the 3.4 evidence lands.
## Public seam (tests + the smoke drive it directly with synthetic cursors);
## guarded on every path: an unknown clip or a freed character never crashes.
func apply_anim_cursor(cursor: Dictionary) -> void:
	if character_bridge == null or player_character == null or cursor.is_empty():
		return
	var state: int = int(cursor.get("state", 0))
	var time_in_state: float = float(cursor.get("time_in_state", 0.0))
	var clip_name := JCAnimState.clip_for_state(JCAnimState.state_name(state))
	var seek := JCAnimState.seek_for_state(state, _applied_anim_state)
	if seek == JCAnimState.SEEK_RESTART:
		var played: Dictionary = character_bridge.play(clip_name)
		if played.get("disposition", "") != "ok":
			return # unknown clip (no clips resolved): keep the pose, never crash
	var advanced: Dictionary = character_bridge.advance(FIXED_DT)
	if advanced.get("disposition", "") != "ok":
		return
	var duration: float = _clip_duration(clip_name)
	var seek_result: Dictionary = character_bridge.seek(JCAnimState.wrap_time(time_in_state, duration))
	if seek_result.get("disposition", "") != "ok":
		return
	_applied_anim_state = state


## The cached clip duration (the build report's clip_names/clip_durations
## parallel arrays); 0.0 for an unknown clip (wrap collapses to 0.0 — the
## seek never NaNs).
func _clip_duration(clip_name: String) -> float:
	var names: Variant = player_character_report.get("clip_names", null)
	var durations: Variant = player_character_report.get("clip_durations", null)
	if names is PackedStringArray and durations is PackedFloat64Array:
		var index: int = (names as PackedStringArray).find(clip_name)
		if index >= 0 and index < (durations as PackedFloat64Array).size():
			return float((durations as PackedFloat64Array)[index])
	return 0.0


## --- W4.5: flight clip playback --------------------------------------------------

## The clip the snapshot's flight phase maps to (the native FLIGHT_CLIP_BY_PHASE
## table; "gliding" splits on canopy_open — still unfolding vs. flying under
## the canopy, where the held-action clips braking > steering > glide take
## over from flight.braking/flight.turn). "ground"/unknown phases map to ""
## (the on-foot driver owns those ticks). Public seam (tests drive it directly
## with synthetic cursors).
func flight_clip_for(flight: Dictionary) -> String:
	var phase_name := str(flight.get("phase_name", ""))
	if phase_name == "gliding" and bool(flight.get("canopy_open", false)):
		# Under the open canopy the held-action clips take over (native
		# precedence: braking > steering > glide; the read-outs are the
		# snapshot's flight.braking / flight.turn, both inside the canonical
		# flight hash). Missing keys default to no action -> the glide clip.
		if bool(flight.get("braking", false)):
			return FLIGHT_BRAKE_CLIP
		var turn := int(flight.get("turn", 0))
		if turn < 0:
			return FLIGHT_STEER_LEFT_CLIP
		if turn > 0:
			return FLIGHT_STEER_RIGHT_CLIP
		return FLIGHT_GLIDE_OPEN_CLIP
	var clip: Variant = FLIGHT_CLIP_BY_PHASE.get(phase_name, "")
	return "" if clip == null else str(clip)


## W4.5: applies the native loop policy to the flight clips on the built
## character. ANIM v2 carries no loop flags (the W3.1 report) and
## build_character gives every clip the decoded LINEAR loop mode; Godot's
## seek() WRAPS at the duration boundary under LINEAR (measured headless:
## seek(1.0) on a 1.0 s clip lands at 0.0), so the one-shot clips switch to
## LOOP_NONE — under LOOP_NONE seek clamps and holds the last frame
## (measured: seek(1.5) on a 1.0 s clip lands at 1.0). LABELLED native: the
## policy is the FLIGHT_LOOPING_CLIPS table, not shipped evidence. Clips the
## character does not carry (the fallback build) are simply not found.
func _apply_flight_loop_policy(player: AnimationPlayer) -> void:
	if player == null:
		return
	var library: AnimationLibrary = player.get_animation_library(StringName(""))
	if library == null:
		return
	for clip_name: String in FLIGHT_CLIP_NAMES:
		if bool(FLIGHT_LOOPING_CLIPS.get(clip_name, false)):
			continue  # looping clips keep the decoded LINEAR loop mode
		var animation: Animation = library.get_animation(StringName(clip_name))
		if animation != null:
			animation.set_loop_mode(Animation.LOOP_NONE)


## The W4.5 flight clip driver: maps the snapshot's flight phase to the shipped
## clip and poses the character with the SAME deterministic contract as
## apply_anim_cursor (play on clip change, advance by FIXED_DT, then seek). The
## seek time is flight.phase_time (already inside the canonical flight hash):
## looping clips WRAP it by the clip duration, one-shot clips CLAMP to the
## duration and hold the last frame (the native FLIGHT_LOOPING_CLIPS table —
## ANIM v2 carries no loop flags, the W3.1 report). An unresolved clip is a
## labelled once-per-run skip, never a crash; without a character this is a
## no-op. Called from _drive_flight_visuals; presentation only — never mutates
## simulation. Public seam (tests drive it directly with synthetic cursors).
func apply_flight_clip(flight: Dictionary) -> void:
	if not bool(flight.get("active", false)):
		_applied_flight_clip = ""
		return
	if character_bridge == null or player_character == null or flight.is_empty():
		return
	var clip_name := flight_clip_for(flight)
	if clip_name.is_empty():
		return
	if clip_name != _applied_flight_clip:
		var played: Dictionary = character_bridge.play(clip_name)
		if played.get("disposition", "") != "ok":
			# unknown clip (not resolved into the character): labelled skip.
			if not _flight_clip_skip_noted:
				_flight_clip_skip_noted = true
				if debug_log != null:
					debug_log.info("flight clip %s unresolved on the player character "
							+ "(clip SARC record %d); flight animation skipped" % [clip_name, FLIGHT_CLIP_SARC_RECORD_ID])
			return
		_applied_flight_clip = clip_name
	var advanced: Dictionary = character_bridge.advance(FIXED_DT)
	if advanced.get("disposition", "") != "ok":
		return
	var duration: float = _clip_duration(clip_name)
	var phase_time: float = float(flight.get("phase_time", 0.0))
	var seek_time: float
	if bool(FLIGHT_LOOPING_CLIPS.get(clip_name, false)):
		seek_time = JCAnimState.wrap_time(phase_time, duration)
	else:
		seek_time = min(phase_time, duration)
	var seek_result: Dictionary = character_bridge.seek(seek_time)
	if seek_result.get("disposition", "") != "ok":
		return


## --- W4.4: parachute canopy + flight HUD -----------------------------------------

## Builds the canopy mesh under World3D (or under this root when World3D is
## absent — the mission-world attachment pattern). Resolution order (guarded
## on every path — a failure is a labelled skip/error, never a crash):
##   1. explicit bytes (tests/the smoke): rbm_bytes verbatim;
##   2. the canopy RBMDL archive record 3863906151 (DECODED) through the
##      content service.
## The mesh builds through JCMeshBridge.build_from_rbm_bytes; every built
## surface gets the deterministic procedural cloth texture (LABELLED: the
## original equi_10_parachute_1.dds pixels are NOT decoded). The instance
## starts hidden — _drive_flight_visuals shows it when the snapshot reports
## the canopy open. Safe to call again (the previous instance is freed
## first); the driver only calls it lazily once per run.
func build_canopy(rbm_bytes: PackedByteArray = PackedByteArray()) -> Dictionary:
	_free_canopy()
	if not ClassDB.class_exists("JCMeshBridge"):
		return {"disposition": "skipped", "reason": "JCMeshBridge not registered"}
	var resolved: PackedByteArray = rbm_bytes
	var source := "explicit bytes (synthetic/tests)"
	if resolved.is_empty():
		if game_bridge == null or not game_bridge.has_method("content_resolve_record"):
			return {"disposition": "skipped", "reason": "no canopy bytes (no bridge)"}
		if not game_bridge.content_ready():
			return {"disposition": "skipped", "reason": "no canopy bytes (no installation content)"}
		resolved = game_bridge.content_resolve_record(CANOPY_RBM_RECORD_ID)
		source = "canopy RBMDL archive record %d (decoded)" % CANOPY_RBM_RECORD_ID
	if resolved.is_empty():
		return {"disposition": "skipped", "reason": "canopy record unresolved"}
	var built: Dictionary = JCMeshBridge.build_from_rbm_bytes(resolved, false)
	var disposition: String = str(built.get("disposition", ""))
	if disposition != "ok" and disposition != "partial":
		return {"disposition": "error", "error": built.get("error", {})}
	var mesh: Mesh = built.get("mesh") as Mesh
	if mesh == null:
		return {"disposition": "error", "error": {"reason": "canopy build ok but no mesh"}}
	_apply_canopy_texture(mesh)
	var instance := MeshInstance3D.new()
	instance.name = CANOPY_NODE_NAME
	instance.mesh = mesh
	instance.visible = false
	var parent: Node = world_3d if world_3d != null else self
	parent.add_child(instance)
	canopy_instance = instance
	canopy_report = {
		"disposition": "ok",
		"source": source,
		"surface_count": int(built.get("surface_count", 0)),
		"build_disposition": disposition,
		"texture_provenance": "procedural",
		"texture_note": "deterministic procedural cloth pattern; the original "
				+ "equi_10_parachute_1.dds pixels are NOT decoded",
	}
	if debug_log != null:
		debug_log.info("canopy attached (%s)" % source)
	return canopy_report


## Applies the deterministic procedural cloth texture to every built surface.
## Pure arithmetic (no clock, no RNG): a 4x4 panel checker in the canopy
## colour with darker seam lines. LABELLED texture_pixels=procedural — the
## original equi_10_parachute_1.dds pixels are NOT decoded (docs decoding
## census), so no original-texture claim is made here.
func _apply_canopy_texture(mesh: Mesh) -> void:
	var image := Image.create(CANOPY_TEXTURE_SIZE, CANOPY_TEXTURE_SIZE, false,
			Image.FORMAT_RGBA8)
	for y: int in range(CANOPY_TEXTURE_SIZE):
		for x: int in range(CANOPY_TEXTURE_SIZE):
			image.set_pixel(x, y, _canopy_pixel(x, y))
	var texture := ImageTexture.create_from_image(image)
	for index: int in range(mesh.get_surface_count()):
		var material := mesh.surface_get_material(index) as StandardMaterial3D
		if material == null:
			continue
		material.albedo_texture = texture
		material.albedo_color = CANOPY_COLOR


## One pixel of the procedural canopy pattern: quadrant checker shading with
## darker seam lines at the panel borders. Deterministic (pure arithmetic;
## floor() keeps it portable — no fmod dependency).
func _canopy_pixel(x: int, y: int) -> Color:
	var span: float = float(CANOPY_TEXTURE_SIZE - 1)
	var u: float = float(x) / span
	var v: float = float(y) / span
	var fu: float = u * 4.0
	var fv: float = v * 4.0
	var seam: bool = (fu - floor(fu)) < 0.04 or (fv - floor(fv)) < 0.04
	var shade: float = 0.72 if (int(u * 4.0) + int(v * 4.0)) % 2 == 0 else 1.0
	if seam:
		shade *= 0.55
	return Color(CANOPY_COLOR.r * shade, CANOPY_COLOR.g * shade,
			CANOPY_COLOR.b * shade, CANOPY_COLOR.a)


## Public seam (tests drive it directly with synthetic dictionaries): renders
## one snapshot flight Dictionary ({active, phase_name, altitude_agl, speed,
## deploy_prompt, ...} — the snapshot["flight"] shape) into the HudLayer
## label. Inactive flight clears the label. Presentation only. Guarded:
## without a HudLayer node (the bare-root test pattern) this is a no-op.
func update_flight_hud(flight: Dictionary) -> void:
	if flight.is_empty():
		return
	if not bool(flight.get("active", false)):
		if flight_hud != null:
			flight_hud.text = ""
		return
	var hud := _ensure_hud()
	if hud == null:
		return  # no HUD layer (tests/bare root): guarded no-op
	flight_hud = hud.labels.get("flight_telemetry") as Label
	hud.apply_flight(flight)


## W4.4 flight driver: reads last_snapshot["flight"] (render reads only) and
##   - drives the flight clip playback (W4.5 apply_flight_clip, phase -> clip),
##   - hides/shows the canopy from flight.canopy_open (the snapshot bool),
##   - places it CANOPY_HEIGHT_OFFSET above the snapshot player position,
##   - builds the canopy lazily once (a failed build is never retried per
##     tick — _canopy_build_attempted),
##   - refreshes the HUD through update_flight_hud.
## Guarded: without a flight field (menu runs, pre-first-step runs, no
## extension) this is a no-op. Called from step_once; never mutates the
## simulation.
func _drive_flight_visuals() -> void:
	var flight: Variant = last_snapshot.get("flight", null)
	if not (flight is Dictionary):
		return
	apply_flight_clip(flight)
	if not bool(flight.get("active", false)):
		if canopy_instance != null:
			canopy_instance.visible = false
		update_flight_hud(flight)
		return
	if canopy_instance == null and not _canopy_build_attempted:
		_canopy_build_attempted = true
		build_canopy()
	if canopy_instance != null and bool(flight.get("canopy_open", false)):
		canopy_instance.visible = true
		var player: Dictionary = last_snapshot.get("player", {})
		var position: Variant = player.get("position", null)
		if position is Array and position.size() == 3:
			canopy_instance.global_position = Vector3(
				float(position[0]),
				float(position[1]) + CANOPY_HEIGHT_OFFSET,
				float(position[2]))
	update_flight_hud(flight)


## Frees the canopy instance and the HUD label (shutdown / re-initialize).
## Node.free() detaches a parented node first, so this is safe whether the
## canopy rides under World3D or the label under HudLayer.
func _free_flight_visuals() -> void:
	_free_canopy()
	flight_hud = null


## --- W5.5: minimal objective HUD -------------------------------------------------
## Presentation only: reads the phase-12 snapshot's mission block, never mutates
## the simulation. W9 replaces this with the decoded HUD panel (layout, icons,
## counters); this is the smallest readable surface for the flow state.

## Public seam (tests drive it with synthetic dictionaries): renders one
## snapshot mission Dictionary ({objective_text, complete, outcome_name,
## counters: [{name, count, target}], ...} — the snapshot["mission"] shape)
## into the HudLayer label. Complete/failed replace the objective text with the
## outcome line. Guarded: without a HudLayer (bare-root test pattern) this is a
## no-op.
func update_mission_hud(mission: Dictionary) -> void:
	if mission.is_empty():
		return
	var hud := _ensure_hud()
	if hud == null:
		return  # no HUD layer (tests/bare root): guarded no-op
	mission_hud = hud.labels.get("objective") as Label
	hud.apply_mission(mission, tick)


## W5.5 driver: reads last_snapshot["mission"] and refreshes the HUD label.
## Guarded: no mission block (menu runs, pre-first-step runs, no extension)
## is a no-op. Called from step_once; never mutates the simulation.
func _drive_mission_hud() -> void:
	var mission: Variant = last_snapshot.get("mission", null)
	if mission is Dictionary:
		update_mission_hud(mission)


## W9.4 driver: composes one minimap frame from the phase-12 snapshot and
## applies it to the HudLayer. Guarded: without a HudLayer, the extension or a
## `minimap_state` method this is a no-op. Presentation only; never mutates the
## simulation.
func _drive_minimap() -> void:
	if hud_layer == null or game_bridge == null:
		return
	if not game_bridge.has_method("minimap_state"):
		return
	var hud := _ensure_hud()
	if hud == null:
		return
	var report: Dictionary = game_bridge.minimap_state(_minimap_snapshot())
	var frame: Dictionary = report.get("frame", {})
	if frame.is_empty():
		return
	minimap_zoom_z = float(frame.get("zoom_z", minimap_zoom_z))
	hud.apply_minimap(frame)


## The minimap input block for game_bridge.minimap_state(): the player
## position/velocity, the native heading (velocity direction while moving; the
## last heading otherwise), horizontal speed, fixed dt, carried zoom and the
## active mission markers (objective category). Actor/vehicle markers stay
## off: the snapshot carries no world positions for them and the original
## plots neither.
func _minimap_snapshot() -> Dictionary:
	var player: Dictionary = last_snapshot.get("player", {})
	var position: Array = player.get("position", [])
	var velocity: Array = player.get("velocity", [])
	var vx := float(velocity[0]) if velocity.size() == 3 else 0.0
	var vz := float(velocity[2]) if velocity.size() == 3 else 0.0
	var hspeed := sqrt(vx * vx + vz * vz)
	if hspeed > 0.1:
		# `native`: yaw convention 0 faces +z (player_controller.hpp), so the
		# heading is atan2(x, z) of the velocity.
		_minimap_heading = atan2(vx, vz)
	var markers: Array = []
	var mission: Dictionary = last_snapshot.get("mission", {})
	for row: Variant in mission.get("markers", []):
		if not (row is Dictionary):
			continue
		if not bool(row.get("active", true)):
			continue
		markers.append({
			"category": "objective",
			"position": row.get("position", Vector3.ZERO),
			"icon": str(row.get("icon", "")),
		})
	var viewport := _hud_viewport_size()
	return {
		"viewport": [viewport.x, viewport.y],
		"player": {"position": position, "velocity": velocity},
		"heading": _minimap_heading,
		"hspeed": hspeed,
		"dt": last_step_dt,
		"zoom_z": minimap_zoom_z,
		"markers": markers,
	}


## Public seam (tests drive it with a synthetic frame Dictionary): applies one
## minimap frame to the HudLayer. Guarded: without a HudLayer this is a no-op.
func update_minimap(frame: Dictionary) -> void:
	var hud := _ensure_hud()
	if hud == null:
		return
	hud.apply_minimap(frame)


## Frees the mission HUD label reference (the label itself is owned by the
## HudLayer tree, freed by _free_hud; shutdown / re-initialize).
func _free_mission_hud() -> void:
	mission_hud = null


## --- W5.6: command-state HUD -----------------------------------------------------
## Presentation only: reads the phase-12 snapshot's command_state block, never
## mutates the simulation. The HUD flags hide the HUD labels, the FMV label
## names the queued movie (W11 plays it), and the status flags show the
## invulnerability/blindness state (their gameplay effect is W6).

## Public seam (tests drive it with synthetic dictionaries): applies one
## snapshot command_state Dictionary ({hud_visible, hud_subject,
## rico_vulnerable, ai_sighted, movie_queue, movie_subject, movie_playing,
## enable_actor_requests, ...}). Guarded: without a HudLayer this is a no-op
## (headless-safe).
func apply_command_state(command_state: Dictionary) -> void:
	if command_state.is_empty():
		return
	update_command_hud(command_state)
	# The HUD flag gates the labels last: a hidden HUD stays hidden even when
	# the command HUD has text to show.
	_apply_hud_visibility(bool(command_state.get("hud_visible", true)))


## Renders the command-state placeholders into the CommandHUD label:
## "FMV: <subject>" while a movie is requested (or "FMV queued: N"), plus
## INVULNERABLE / AI BLIND lines while those flags are asserted. Empty text
## keeps the label hidden.
func update_command_hud(command_state: Dictionary) -> void:
	var hud := _ensure_hud()
	if hud == null:
		return  # no HUD layer (tests/bare root): guarded no-op
	command_hud = hud.command_label
	hud.set_command_text(command_state)


## Applies the HUD visibility flag to the presentation labels only (never the
## fade overlay: a fade is a screen effect, not HUD content). The front-end HUD
## master switch gates it: a hidden master keeps the HUD hidden.
func _apply_hud_visibility(visible: bool) -> void:
	if hud_control == null:
		return
	var effective := visible and frontend_hud_enabled
	if effective:
		hud_control.show_hud()
	else:
		hud_control.hide_hud()


## W5.6 driver: reads last_snapshot["command_state"] and refreshes the
## placeholders. Guarded: no block (menu runs, pre-first-step runs, no
## extension) is a no-op. Called from step_once; never mutates the simulation.
func _drive_command_state() -> void:
	var command_state: Variant = last_snapshot.get("command_state", null)
	if command_state is Dictionary:
		apply_command_state(command_state)


## Drops the command-state HUD label reference (owned by the HudLayer tree).
func _free_command_hud() -> void:
	command_hud = null


## --- W6.2/W6.3: combat presentation -------------------------------------------------
## Presentation only: reads the snapshot's combat block, never mutates the
## simulation. The HUD consumes health/armour/ammo, the muzzle quad flashes on
## the shot-sequence edge, the decoded fire sound id resolves to a shipped
## family natively (a labelled skip otherwise) and a destroyed actor hides its
## realized node with the destroyed `.lod` recorded as a label (the mesh swap
## itself stays a W6.3 presentation follow-up).


## Public seam (tests drive it with synthetic dictionaries): applies one
## snapshot combat block. Guarded and headless-safe.
func apply_combat_state(block: Dictionary) -> void:
	if block.is_empty():
		return
	update_combat_hud(block)
	_drive_muzzle_flash(block)
	_drive_combat_audio(block)
	_drive_destroyed_actors(block)


## HUD combat panel: health fraction + text, ammo and weapon slots.
func update_combat_hud(block: Dictionary) -> void:
	var hud := _ensure_hud()
	if hud == null:
		return  # no HUD layer (tests/bare root): guarded no-op
	hud.apply_combat(block)


## W6 driver: reads last_snapshot["combat"] and refreshes the presentation.
func _drive_combat_state() -> void:
	var combat: Variant = last_snapshot.get("combat", null)
	if combat is Dictionary:
		apply_combat_state(combat)


## Muzzle flash: a new shot sequence shows the quad for MUZZLE_FLASH_TICKS
## fixed ticks; a repeated block only ages it. The node is a simple unshaded
## quad (no particle system: W2.7 owns the authored muzzle effect).
func _drive_muzzle_flash(block: Dictionary) -> void:
	var shot := int(block.get("shot_sequence", 0))
	if shot == _last_shot_sequence:
		if muzzle_flash_ticks_left > 0:
			muzzle_flash_ticks_left -= 1
			if muzzle_flash_ticks_left == 0 and muzzle_flash != null \
					and is_instance_valid(muzzle_flash):
				muzzle_flash.visible = false
		return
	_last_shot_sequence = shot
	muzzle_flash_ticks_left = MUZZLE_FLASH_TICKS
	var flash := _ensure_muzzle_flash()
	if flash != null:
		flash.visible = true
		spawn_particle_event("muzzle_flash", flash.global_position)


## The muzzle quad, parented to the weapon socket (W3.4) when it exists, else
## the camera. Null (a labelled skip) when neither node exists: bare-root and
## headless runs keep the tick counter only.
func _ensure_muzzle_flash() -> MeshInstance3D:
	if muzzle_flash != null and is_instance_valid(muzzle_flash):
		return muzzle_flash
	var parent: Node3D = null
	if weapon_socket != null and is_instance_valid(weapon_socket):
		parent = weapon_socket
	elif camera != null and is_instance_valid(camera):
		parent = camera
	if parent == null:
		return null
	var flash := MeshInstance3D.new()
	flash.name = "MuzzleFlash"
	var quad := QuadMesh.new()
	quad.size = Vector2(0.22, 0.22)
	flash.mesh = quad
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = Color(1.0, 0.85, 0.35, 0.9)
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	flash.material_override = material
	flash.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	parent.add_child(flash)
	muzzle_flash = flash
	return flash


## Weapon audio: the decoded fire sound id maps to a shipped one-shot family
## through the native C++ mapping (single source, exposed on the bridge). No
## mapping or no bridge = a counted, logged skip; the W10 audio director plays
## the request when the bank holds the family.
func _drive_combat_audio(block: Dictionary) -> void:
	var sound_id := int(block.get("last_fire_sound_id", -1))
	if sound_id == _last_fire_sound_id:
		return
	_last_fire_sound_id = sound_id
	if sound_id < 0:
		return
	var family := ""
	if game_bridge != null and game_bridge.has_method("weapon_fire_sound_name"):
		family = str(game_bridge.weapon_fire_sound_name(sound_id))
	if family.is_empty():
		combat_audio_skips += 1
		if debug_log != null:
			debug_log.info("combat audio skipped: no shipped family for sound id %d" % sound_id)
		return
	if game_bridge == null or not game_bridge.has_method("audio_play"):
		combat_audio_skips += 1
		return
	var request := {
		"name": family,
		"bus": "sfx",
		"dimension": "world_3d",
		"priority": 5,
	}
	var player_block: Dictionary = last_snapshot.get("player", {})
	var position: Variant = player_block.get("position", null)
	if position is Array and (position as Array).size() == 3:
		request["position"] = Vector3(float(position[0]), float(position[1]), float(position[2]))
	var played: Dictionary = game_bridge.audio_play(request)
	if played.get("disposition", "") != "ok":
		combat_audio_skips += 1
		if debug_log != null:
			debug_log.info("combat audio skipped: %s did not resolve" % family)


## Destroyed actor swap: on the destroyed spawn-index edge, hide the realized
## actor node and record the destroyed `.lod` label on it. The actual mesh
## swap is a labelled follow-up (the reference is decoded, the Godot asset
## swap is not wired here).
func _drive_destroyed_actors(block: Dictionary) -> void:
	var index := int(block.get("last_destroyed_spawn_index", -1))
	if index < 0 or index == _last_destroyed_index:
		return
	_last_destroyed_index = index
	var lod := str(block.get("last_destroyed_lod", ""))
	_destroyed_labels[index] = lod
	var node: Variant = _actor_nodes_by_spawn.get(index, null)
	if node is Node and is_instance_valid(node):
		(node as Node).visible = false
		(node as Node).set_meta("destroyed_lod", lod)
		if debug_log != null:
			debug_log.info("actor %d destroyed; .lod swap labelled (%s)" % [
				index, lod if not lod.is_empty() else "no destroyed lod authored"])
	elif debug_log != null:
		debug_log.info("actor %d destroyed; no realized node to swap" % index)


## Indexes the realized spawn outcomes of one mission by spawn index so a
## destroyed actor can find its node. Rebuilt on every mission start.
func _index_realized_actors(spawns: Dictionary) -> void:
	_actor_nodes_by_spawn.clear()
	_destroyed_labels.clear()
	_last_destroyed_index = -1
	var outcomes: Variant = spawns.get("outcomes", [])
	if not (outcomes is Array):
		return
	for outcome: Variant in outcomes:
		if not (outcome is Dictionary):
			continue
		var entry := outcome as Dictionary
		if str(entry.get("status", "")) != "spawned":
			continue
		var node: Variant = entry.get("node", null)
		if node is Node and is_instance_valid(node):
			_actor_nodes_by_spawn[int(entry.get("spawn_index", -1))] = node
			# W7.1: decorate realized vehicle actors with the tire model and
			# the decoded seat attachment markers (presentation only).
			if node is Node3D and str(entry.get("kind", "")) == "vehicle":
				_decorate_vehicle_actor(node as Node3D, entry)


## --- W7.1: vehicle actor node structure -------------------------------------
## Presentation only: the C++ spawn path carries the vehicle's body mesh (the
## actor node itself), the tire `.lod`'s built ArrayMesh and the decoded seat
## table; this decorates the actor node with one "TireModel" MeshInstance3D
## (no wheel placement is invented: the W7.3 physics wheel hardpoints own it)
## and one Marker3D per decoded seat, transformed by the authored Matrix4x3
## (basis columns + translation, docs section 2.6). Returns the child count.

## Authored Matrix4x3 (12 column-major floats: basis columns 0..8, translation
## 9..11) -> Godot Transform3D. Pure; a short/invalid array yields identity.
func vehicle_seat_transform(matrix: PackedFloat32Array) -> Transform3D:
	if matrix.size() < 12:
		return Transform3D.IDENTITY
	var x_axis := Vector3(matrix[0], matrix[1], matrix[2])
	var y_axis := Vector3(matrix[3], matrix[4], matrix[5])
	var z_axis := Vector3(matrix[6], matrix[7], matrix[8])
	var origin := Vector3(matrix[9], matrix[10], matrix[11])
	return Transform3D(Basis(x_axis, y_axis, z_axis), origin)


## Decorates one realized vehicle actor node with its tire model and seat
## markers. `outcome` is the realize_spawn Dictionary (tire_mesh, seats). The
## node keeps its body mesh; children are added in fixed order (tire first,
## then seats in table order: driver, gunner, back). Headless-safe: a missing
## tire or an empty seat list is a no-op part, never an error.
func _decorate_vehicle_actor(node: Node3D, outcome: Dictionary) -> int:
	var added := 0
	var tire_mesh: Variant = outcome.get("tire_mesh", null)
	if tire_mesh is Mesh:
		var tire := MeshInstance3D.new()
		tire.name = "TireModel"
		tire.mesh = tire_mesh as Mesh
		tire.set_meta("provenance", "decoded")
		tire.set_meta("placement", "unplaced: W7.3 wheel hardpoints own it")
		node.add_child(tire)
		added += 1
	var seats: Variant = outcome.get("seats", [])
	if seats is Array:
		for index: int in range((seats as Array).size()):
			var seat: Variant = seats[index]
			if not (seat is Dictionary):
				continue
			var seat_data := seat as Dictionary
			var marker := Marker3D.new()
			marker.name = "Seat_%d_%s" % [index, str(seat_data.get("kind_name", "unknown"))]
			marker.transform = vehicle_seat_transform(seat_data.get("matrix", PackedFloat32Array()))
			marker.set_meta("seat_kind", str(seat_data.get("kind_name", "unknown")))
			marker.set_meta("gun_available", bool(seat_data.get("gun_available", false)))
			marker.set_meta("gunner_clip", str(seat_data.get("gunner_clip", "")))
			node.add_child(marker)
			added += 1
	return added


## --- W7.4: mounted gun presentation -----------------------------------------
## Presentation only: reads the snapshot's vehicle gun read-out, never mutates
## the simulation. The decoded effect/sound ids resolve natively (the same
## bridge mapping the on-foot combat uses); the muzzle quad is a minimal
## native visual at the decoded mount pivot.

## Public seam (tests drive it with synthetic dictionaries): the presentation
## row of a mounted gunner read-out, or {} outside a mounted, entered gunner
## seat. Pure.
func mounted_gun_presentation(vehicle: Dictionary) -> Dictionary:
	if not bool(vehicle.get("mounted", false)) \
			or int(vehicle.get("seat_kind", -1)) != 1 \
			or not bool(vehicle.get("gun_entered", false)):
		return {}
	var muzzle: Variant = vehicle.get("gun_muzzle", PackedFloat32Array())
	var position := Vector3.ZERO
	if muzzle is Array and (muzzle as Array).size() == 3:
		position = Vector3(float(muzzle[0]), float(muzzle[1]), float(muzzle[2]))
	elif muzzle is PackedFloat32Array and (muzzle as PackedFloat32Array).size() == 3:
		position = Vector3(muzzle[0], muzzle[1], muzzle[2])
	return {
		"weapon_id": int(vehicle.get("gun_weapon_id", -1)),
		"weapon_name": str(vehicle.get("gun_weapon_name", "")),
		"yaw": float(vehicle.get("gun_yaw", 0.0)),
		"pitch": float(vehicle.get("gun_pitch", 0.0)) + float(vehicle.get("gun_recoil", 0.0)),
		"recoil": float(vehicle.get("gun_recoil", 0.0)),
		"muzzle": position,
		"shots": int(vehicle.get("gun_shots", 0)),
		"ammo": int(vehicle.get("gun_ammo", 0)),
		"cooldown_ticks": int(vehicle.get("gun_cooldown_ticks", 0)),
		"muzzle_effect": str(vehicle.get("gun_muzzle_effect", "")),
		"fire_sound_id": int(vehicle.get("gun_fire_sound_id", -1)),
		"impact_effect": str(vehicle.get("gun_impact_effect", "")),
		"impact_sound_id": int(vehicle.get("gun_impact_sound_id", -1)),
		"impact_material": str(vehicle.get("gun_impact_material_name", "unknown")),
	}


## W7.4 driver: reads last_snapshot["vehicle"] and presents the mounted gun.
func _drive_mounted_gun() -> void:
	var vehicle: Variant = last_snapshot.get("vehicle", null)
	if not (vehicle is Dictionary):
		return
	var row := mounted_gun_presentation(vehicle as Dictionary)
	if row.is_empty():
		return
	var shots := int(row.get("shots", 0))
	if shots == _last_mounted_gun_shots:
		if mounted_muzzle_flash_ticks_left > 0:
			mounted_muzzle_flash_ticks_left -= 1
			if mounted_muzzle_flash_ticks_left == 0 and mounted_muzzle_flash != null \
					and is_instance_valid(mounted_muzzle_flash):
				mounted_muzzle_flash.visible = false
		return
	if shots < _last_mounted_gun_shots:
		# A new seat session restarted the census: re-arm the edge silently.
		_last_mounted_gun_shots = shots
		return
	_last_mounted_gun_shots = shots
	mounted_muzzle_flash_ticks_left = MUZZLE_FLASH_TICKS
	var muzzle: Vector3 = row.get("muzzle", Vector3.ZERO)
	var flash := _ensure_mounted_muzzle_flash()
	if flash != null:
		flash.global_position = muzzle
		flash.visible = true
	_play_mounted_gun_audio(int(row.get("fire_sound_id", -1)), muzzle)


## The mount muzzle quad, parented to the world (null in bare-root runs).
func _ensure_mounted_muzzle_flash() -> MeshInstance3D:
	if mounted_muzzle_flash != null and is_instance_valid(mounted_muzzle_flash):
		return mounted_muzzle_flash
	if world_3d == null or not is_instance_valid(world_3d):
		return null
	var flash := MeshInstance3D.new()
	flash.name = "MountedMuzzleFlash"
	var quad := QuadMesh.new()
	quad.size = Vector2(0.3, 0.3)
	flash.mesh = quad
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = Color(1.0, 0.85, 0.35, 0.9)
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	material.billboard_mode = BaseMaterial3D.BILLBOARD_ENABLED
	flash.material_override = material
	flash.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	world_3d.add_child(flash)
	mounted_muzzle_flash = flash
	return flash


## The mounted gun's fire sound: the decoded id maps to a shipped one-shot
## family through the native bridge mapping (same rule as the on-foot combat).
## No mapping, no bridge or no bank = a counted labelled skip.
func _play_mounted_gun_audio(sound_id: int, position: Vector3) -> void:
	if sound_id < 0:
		return
	var family := ""
	if game_bridge != null and game_bridge.has_method("weapon_fire_sound_name"):
		family = str(game_bridge.weapon_fire_sound_name(sound_id))
	if family.is_empty() or game_bridge == null or not game_bridge.has_method("audio_play"):
		mounted_gun_audio_skips += 1
		return
	var request := {
		"name": family,
		"bus": "sfx",
		"dimension": "world_3d",
		"priority": 5,
		"position": position,
	}
	var played: Dictionary = game_bridge.audio_play(request)
	if played.get("disposition", "") != "ok":
		mounted_gun_audio_skips += 1


## --- W6.4: agent AI presentation -------------------------------------------
## Presentation only: reads the snapshot's agents block and maps each agent
## row onto the shared animation vocabulary (the same JcAnimState ordinals the
## player driver uses). Facing is applied to the realized actor node when one
## exists; the mapping itself is pure so headless tests can pin it.

## Activity ordinal (JcAgentActivity) -> anim-state ordinal (JcAnimState):
## idle/patrol/alert/engage/search/dead -> Idle/Walk/Aim/Fire/Walk/Dead.
const AGENT_ACTIVITY_ANIM := [0, 1, 7, 8, 1, 14]


## One presentation row per agent snapshot row (ascending spawn index, the
## session's order). Guarded: an empty/malformed block yields an empty Array.
func agent_presentation_rows(block: Dictionary) -> Array:
	var rows: Array = []
	var entries: Variant = block.get("rows", [])
	if not (entries is Array):
		return rows
	for entry: Variant in entries:
		if not (entry is Dictionary):
			continue
		var row := entry as Dictionary
		var activity := int(row.get("activity", 0))
		var fallback := int(AGENT_ACTIVITY_ANIM[clampi(activity, 0, AGENT_ACTIVITY_ANIM.size() - 1)])
		rows.append({
			"spawn_index": int(row.get("spawn_index", -1)),
			"activity": activity,
			"activity_name": str(row.get("activity_name", "unknown")),
			"faction": int(row.get("faction", -1)),
			"yaw": float(row.get("aim_yaw", 0.0)),
			"pitch": float(row.get("aim_pitch", 0.0)),
			"moving": bool(row.get("moving", false)),
			"firing": bool(row.get("firing", false)),
			"health": float(row.get("health", 0.0)),
			"anim_state": int(row.get("anim_state", fallback)),
		})
	return rows


## Applies the agent presentation rows to the realized actor nodes indexed by
## spawn index: facing yaw plus activity/animation metadata. Returns the number
## nodes updated. Headless-safe: no node (or a non-Node3D) is a skip.
func apply_agent_ai_state(block: Dictionary) -> int:
	var applied := 0
	for row: Dictionary in agent_presentation_rows(block):
		var node: Variant = _actor_nodes_by_spawn.get(row["spawn_index"], null)
		if not (node is Node3D) or not is_instance_valid(node):
			continue
		var actor := node as Node3D
		actor.rotation.y = row["yaw"]
		actor.set_meta("ai_activity", row["activity_name"])
		actor.set_meta("ai_anim_state", row["anim_state"])
		applied += 1
	return applied


## W6.4 driver: reads last_snapshot["agents"] and refreshes the presentation.
func _drive_agent_ai() -> void:
	var agents: Variant = last_snapshot.get("agents", null)
	if agents is Dictionary:
		apply_agent_ai_state(agents)


## --- W6.5/W6.6: projectile + ragdoll presentation ---------------------------
## Presentation only: reads the snapshot's projectiles/ragdolls blocks, never
## mutates the simulation. The visuals are minimal and labelled native: the
## shared muzzle quad flashes on a new impact (no particle system -- W2.7 owns
## the authored effects), and a ragdoll row parks the actor node (the reference
## hides the static agent mesh) while keeping the pure-pose hash as metadata
## for the bone driver. Headless-safe: no node is required.

## One presentation row per projectile snapshot row (ascending id). Guarded:
## an empty/malformed block yields an empty Array.
func projectile_presentation_rows(block: Dictionary) -> Array:
	var rows: Array = []
	var entries: Variant = block.get("rows", [])
	if not (entries is Array):
		return rows
	for entry: Variant in entries:
		if not (entry is Dictionary):
			continue
		var row := entry as Dictionary
		rows.append({
			"id": int(row.get("id", 0)),
			"kind": int(row.get("kind", 0)),
			"kind_name": str(row.get("kind_name", "unknown")),
			"placement": int(row.get("placement", 0)),
			"placement_name": str(row.get("placement_name", "none")),
			"position": row.get("position", []),
			"fuse_ticks_left": int(row.get("fuse_ticks_left", 0)),
		})
	return rows


## One presentation row per ragdoll snapshot row (ascending spawn index).
func ragdoll_presentation_rows(block: Dictionary) -> Array:
	var rows: Array = []
	var entries: Variant = block.get("rows", [])
	if not (entries is Array):
		return rows
	for entry: Variant in entries:
		if not (entry is Dictionary):
			continue
		var row := entry as Dictionary
		rows.append({
			"spawn_index": int(row.get("spawn_index", -1)),
			"logical_index": int(row.get("logical_index", 0)),
			"active": bool(row.get("active", false)),
			"pose_hash": int(row.get("pose_hash", 0)),
			"parts": row.get("parts", []),
		})
	return rows


## The decoded 11-part lane names in JCRagdollPartKind order (physics/
## ragdoll.hpp): the bone driver matches these against the character
## skeleton's bone names.
const RAGDOLL_PART_NAMES := ["pelvis", "torso", "head", "upper_arm_l",
	"upper_arm_r", "lower_arm_l", "lower_arm_r", "upper_leg_l", "upper_leg_r",
	"lower_leg_l", "lower_leg_r"]


## One pose row per part of a ragdoll snapshot row: the lane name plus the
## pure position/rotation the session simulated. Guarded: malformed entries
## are skipped, never guessed.
func ragdoll_part_pose_rows(row: Dictionary) -> Array:
	var poses: Array = []
	var parts: Variant = row.get("parts", [])
	if not (parts is Array):
		return poses
	for lane: int in range(mini(parts.size(), RAGDOLL_PART_NAMES.size())):
		var part: Variant = parts[lane]
		if not (part is Dictionary):
			continue
		var entry := part as Dictionary
		poses.append({
			"part": lane,
			"name": RAGDOLL_PART_NAMES[lane],
			"position": entry.get("position", []),
			"rotation": entry.get("rotation", []),
		})
	return poses


## Applies the projectile block: rows plus the impact flash edge. Returns the
## row count.
func apply_projectile_state(block: Dictionary) -> int:
	projectile_rows = projectile_presentation_rows(block)
	last_impact_effect = str(block.get("last_impact_effect", ""))
	var impacts := int(block.get("impacts", 0))
	var explosions := int(block.get("explosions", 0))
	if impacts > _last_projectile_impacts or explosions > _last_projectile_explosions:
		muzzle_flash_ticks_left = maxi(muzzle_flash_ticks_left, PROJECTILE_FLASH_TICKS)
		if muzzle_flash != null and is_instance_valid(muzzle_flash):
			muzzle_flash.visible = true
		var hit_position := Vector3.ZERO
		var has_position := false
		for row: Dictionary in projectile_rows:
			var position: Variant = row.get("position", null)
			if position is Array and (position as Array).size() == 3:
				hit_position = Vector3(float(position[0]), float(position[1]), float(position[2]))
				has_position = true
				break
		if has_position:
			if explosions > _last_projectile_explosions:
				spawn_particle_event("explosion", hit_position)
			else:
				spawn_particle_event("bullet_impact", hit_position)
	_last_projectile_impacts = impacts
	_last_projectile_explosions = explosions
	return projectile_rows.size()


## Applies the ragdoll block to the realized actor nodes: the node is parked
## (hidden) and carries the pose hash. Returns the number of nodes updated.
func apply_ragdoll_state(block: Dictionary) -> int:
	ragdoll_rows = ragdoll_presentation_rows(block)
	var applied := 0
	for row: Dictionary in ragdoll_rows:
		var node: Variant = _actor_nodes_by_spawn.get(row["spawn_index"], null)
		if not (node is Node3D) or not is_instance_valid(node):
			continue
		var actor := node as Node3D
		actor.visible = false
		actor.set_meta("ragdoll_pose_hash", row["pose_hash"])
		actor.set_meta("ragdoll_active", row["active"])
		applied += 1
	return applied


## W6.5/W6.6 driver: reads last_snapshot["projectiles"]/["ragdolls"].
func _drive_projectiles_and_ragdolls() -> void:
	var projectiles: Variant = last_snapshot.get("projectiles", null)
	if projectiles is Dictionary:
		apply_projectile_state(projectiles)
	var ragdolls: Variant = last_snapshot.get("ragdolls", null)
	if ragdolls is Dictionary:
		apply_ragdoll_state(ragdolls)


## W8.3 water contact driver: maps the snapshot water_fx events to particle
## one-shots (JCWaterFx.spawn, headless-safe) and splash audio through the W10
## audio bridge. Every unresolved texture/audio path is counted and labelled,
## never fabricated. Guarded: no water_fx block (menu runs, pre-first-step,
## no extension) is a no-op. Presentation only; never mutates simulation.
func _drive_water_fx() -> void:
	var block: Variant = last_snapshot.get("water_fx", null)
	if not (block is Dictionary):
		return
	var events: Variant = (block as Dictionary).get("events", [])
	if not (events is Array):
		return
	for entry: Variant in events:
		if not (entry is Dictionary):
			continue
		var event: Dictionary = entry
		var sound: Dictionary = JCWaterFx.play_audio(game_bridge, event)
		if not bool(sound.get("played", false)):
			water_audio_skips += 1
		var effect: Dictionary = JCParticleLayer.effect_for(
			particle_plan, JCWaterFx.plan_event_name(int(event.get("kind", -1))))
		var emitter: CPUParticles3D = JCWaterFx.spawn(world_3d, event, game_bridge, effect)
		if emitter == null:
			water_fx_skips += 1
			continue
		emitter.finished.connect(emitter.queue_free)
		water_fx_live.append(emitter)
	# Bounded presentation: free the oldest one-shots beyond the cap.
	while water_fx_live.size() > JCWaterFx.MAX_LIVE_EMITTERS:
		var oldest: Variant = water_fx_live.pop_front()
		if oldest is Node and is_instance_valid(oldest):
			(oldest as Node).queue_free()


## Frees every live water one-shot (shutdown / re-initialize).
func _free_water_fx() -> void:
	for entry: Variant in water_fx_live:
		if entry is Node and is_instance_valid(entry):
			(entry as Node).queue_free()
	water_fx_live.clear()


## --- W11.1: FMV playback ---------------------------------------------------------
## Presentation only: the movie layer observes the snapshot command-state and
## advances on the fixed tick. It has no mission VM reference: a finished or
## skipped movie is reported through its signal, and THIS root forwards the
## report to the mission owner (the native bridge -> MissionRuntime feeds the
## authored stop/skip token). "Decode never advances mission state."

## Creates the FMV node under the scene's MovieLayer (or this root in the
## bare-root test pattern) and binds the optional bridge as its pure timing
## helper source. Idempotent; safe to call again after _free_movie_layer.
func _create_movie_layer() -> void:
	if movie_control != null:
		return
	var movie := JCMovieLayer.new()
	movie.name = "MoviePlayer"
	if movie_layer != null:
		movie_layer.add_child(movie)
	else:
		add_child(movie)
	movie.set_timing_source(game_bridge)
	movie.movie_finished.connect(_on_movie_finished)
	movie_control = movie


## Frees the FMV node and its players. Safe when none exists.
func _free_movie_layer() -> void:
	if movie_control != null and is_instance_valid(movie_control):
		movie_control.free()
	movie_control = null
	_movie_drops_reported = 0


## Registers one converted movie (metadata.json path) on the FMV layer. The
## manifest is the layout source: the video file and every audio track path
## resolve from its directory. Returns the movie_layer.gd register shape.
func register_movie(subject: String, manifest_path: String,
		audio_bus: String = JCMovieLayer.DEFAULT_AUDIO_BUS) -> Dictionary:
	if movie_control == null:
		_create_movie_layer()
	if movie_control == null:
		return {"disposition": "error", "subject": subject, "manifest": {},
				"error": {"reason": "no movie layer"}}
	return movie_control.register_movie(subject, manifest_path, audio_bus)


## Registers one converted movie from manifest TEXT (tests / in-memory).
func register_movie_from_manifest(subject: String, manifest_text: String,
		video_path: String = "", audio_dir: String = "",
		audio_bus: String = JCMovieLayer.DEFAULT_AUDIO_BUS) -> Dictionary:
	if movie_control == null:
		_create_movie_layer()
	if movie_control == null:
		return {"disposition": "error", "subject": subject, "manifest": {},
				"error": {"reason": "no movie layer"}}
	return movie_control.register_movie_from_manifest(subject, manifest_text, video_path,
			audio_dir, audio_bus)


## The globalized untracked video import root (build/import/video).
static func video_import_root() -> String:
	return ProjectSettings.globalize_path(VIDEO_IMPORT_DIR).simplify_path()


## W14.24: registers the converted movies the subject index lists for
## `mission_id`, so a mission's CGuiFMVObject play tokens resolve to real
## content. tools/convert_mission_fmv.py owns the native subject mapping and
## writes `<video root>/mission_movies.json`; this root never guesses a
## subject. `video_root` overrides the production import root in tests.
## Missing index or mission rows are a normal "missing" (the mission then
## reports labelled missing content), never a crash. Returns
## {disposition, mission, registered, skipped, error}.
func register_mission_movies(mission_id: String, video_root: String = "") -> Dictionary:
	var report: Dictionary = {
		"disposition": "missing",
		"mission": mission_id,
		"registered": [],
		"skipped": [],
		"error": {},
	}
	if mission_id.is_empty():
		report["disposition"] = "error"
		report["error"] = {"reason": "empty mission id"}
		return report
	if video_root.is_empty():
		video_root = video_import_root()
	var index_path: String = video_root.path_join(MISSION_MOVIE_INDEX_NAME)
	if not FileAccess.file_exists(index_path):
		return report
	var text: String = FileAccess.get_file_as_string(index_path)
	var parsed: Variant = JSON.parse_string(text)
	if not (parsed is Dictionary):
		report["disposition"] = "error"
		report["error"] = {"reason": "movie index is not a JSON object: %s" % index_path}
		return report
	var missions: Variant = (parsed as Dictionary).get("missions", {})
	if not (missions is Dictionary):
		report["disposition"] = "error"
		report["error"] = {"reason": "movie index has no missions object: %s" % index_path}
		return report
	var rows: Variant = (missions as Dictionary).get(mission_id, [])
	if not (rows is Array):
		report["disposition"] = "error"
		report["error"] = {"reason": "movie index rows are not an array: %s" % mission_id}
		return report
	for row: Variant in rows:
		if not (row is Dictionary):
			report["skipped"].append({"subject": "", "reason": "row is not an object"})
			continue
		var subject: String = String((row as Dictionary).get("subject", ""))
		var manifest: String = String((row as Dictionary).get("manifest", ""))
		if subject.is_empty() or manifest.is_empty():
			report["skipped"].append({"subject": subject,
					"reason": "row misses subject or manifest"})
			continue
		var registered: Dictionary = register_movie(subject, video_root.path_join(manifest))
		if String(registered.get("disposition", "")) == "ok":
			report["registered"].append(subject)
		else:
			report["skipped"].append({"subject": subject,
					"reason": str((registered.get("error", {}) as Dictionary).get(
							"reason", "registration rejected"))})
	if not (report["registered"] as Array).is_empty():
		report["disposition"] = "ok"
	return report


## W11.1 driver: hands the snapshot command-state to the FMV layer and advances
## it one fixed tick while it plays. wall_start is the mission tick time (a
## parameter; the layer never reads a clock). Guarded no-op without a snapshot
## or a movie layer.
func _drive_movie_layer() -> void:
	if movie_control == null:
		return
	var command_state: Variant = last_snapshot.get("command_state", null)
	if command_state is Dictionary:
		movie_control.observe_command_state(command_state, float(tick) * FIXED_DT)
	if movie_control.playing:
		movie_control.advance(FIXED_DT)
	_forward_movie_drops()


## Forwards the FMV layer's queue-drop count to the diagnostics counter
## (`movie_queue_drops`) through the bridge's narrow note accessor, which
## reaches JCGameSession::note_instrumentation. Delta-based and
## presentation-only: the counter never enters the simulation canonical hash.
## Guarded no-op without a movie layer or a bridge that exposes the accessor.
func _forward_movie_drops() -> void:
	if movie_control == null:
		return
	var total: int = int(movie_control.movie_drops)
	if total <= _movie_drops_reported:
		return
	var delta: int = total - _movie_drops_reported
	_movie_drops_reported = total
	if game_bridge != null and game_bridge.has_method("diagnostics_note"):
		game_bridge.diagnostics_note("movie_queue_drops", delta)


## The FMV report forwarder: the movie layer only reported a presentation fact;
## the mission owner (the session behind the bridge) decides what it means and
## feeds the authored stop/skip token. Guarded: no bridge/mission is a no-op.
func _on_movie_finished(subject: String, skipped: bool) -> void:
	_forward_movie_drops()
	if game_bridge == null or not game_bridge.has_method("movie_finish"):
		return
	var result: Dictionary = game_bridge.movie_finish(skipped)
	if debug_log != null and String(result.get("disposition", "")) == "error":
		debug_log.warn("movie finish not applied for '%s': %s" %
				[subject, str(result.get("error", {}))])


## --- W11.3: loading screen, transition fade, pause menu -------------------------
## Presentation/input-gate only. Every transition is tick-driven (no wall
## clock) and headless-safe (plain Control nodes, no DisplayServer calls).
## Pause follows the project's decoded-adjacent rule "pause = input gate, not
## clock stop": the fixed tick keeps running while the menu is open
## (src/runtime/game_session.hpp W0.4/W0.6; docs/decoding-reference.md is
## silent on pause, so the policy stays labelled native).

## The node that owns the W11.3 overlays: HudLayer when the scene has one
## (its CanvasLayer draws above the default layer, and later siblings draw
## above the HUD Control), else MenuLayer, else this root (bare-root tests).
func _overlay_parent() -> Node:
	if hud_layer != null:
		return hud_layer
	if menu_layer != null:
		return menu_layer
	return self


## The loading overlay, created lazily (loading_layer.gd).
func _ensure_loading_layer() -> JCLoadingLayer:
	if loading_layer != null and is_instance_valid(loading_layer):
		return loading_layer
	var layer := JCLoadingLayer.new()
	layer.name = LOADING_NODE_NAME
	_overlay_parent().add_child(layer)
	layer.ensure_built()
	loading_layer = layer
	return loading_layer


## Frees the loading overlay. Safe when none exists.
func _free_loading_layer() -> void:
	if loading_layer != null and is_instance_valid(loading_layer):
		loading_layer.free()
	loading_layer = null


## Shows the loading overlay at full opacity for a new load. total_steps <= 0
## is an indeterminate load. Guarded: never a crash without a scene.
func begin_loading(subject: String, total_steps: int = 0) -> void:
	var layer := _ensure_loading_layer()
	if layer != null:
		var parent := layer.get_parent()
		if parent != null:
			parent.move_child(layer, parent.get_child_count() - 1)
		layer.begin_loading(subject, total_steps)


## Reports load progress to the overlay (no-op without one).
func set_loading_progress(done: int, total: int) -> void:
	if loading_layer != null and is_instance_valid(loading_layer):
		loading_layer.set_progress(done, total)


## Starts the overlay's tick-driven fade-out (fade_ticks < 0 uses the native
## default). The overlay hides once the fade completes in step_once.
func finish_loading(fade_ticks: int = -1) -> void:
	if loading_layer == null or not is_instance_valid(loading_layer):
		return
	if fade_ticks < 0:
		fade_ticks = JCLoadingLayer.FADE_TICKS
	loading_layer.finish_loading(fade_ticks)


## True while the loading overlay is shown or still fading out.
func is_loading() -> bool:
	return loading_layer != null and is_instance_valid(loading_layer) and loading_layer.loading


## The pause menu, created lazily (pause_menu.gd).
func _ensure_pause_menu() -> JCPauseMenu:
	if pause_menu != null and is_instance_valid(pause_menu):
		return pause_menu
	var menu := JCPauseMenu.new()
	menu.name = PAUSE_MENU_NODE_NAME
	_overlay_parent().add_child(menu)
	menu.ensure_built()
	menu.resume_requested.connect(_on_pause_resume_requested)
	menu.save_load_requested.connect(_on_pause_save_load_requested)
	menu.quit_requested.connect(_on_pause_quit_requested)
	pause_menu = menu
	return pause_menu


## Frees the pause menu. Safe when none exists.
func _free_pause_menu() -> void:
	if pause_menu != null and is_instance_valid(pause_menu):
		pause_menu.free()
	pause_menu = null


## Sets the pause state (the input gate flag). Presentation-only regarding the
## session: the pause bit sent by apply_pause_input keeps the native session
## sub-state in sync. The caller may be a key edge or the menu.
func set_paused(value: bool) -> void:
	if paused == value:
		_sync_pause_presentation()
		return
	paused = value
	if input_bridge != null:
		input_bridge.gated = value
	_sync_pause_presentation()
	_apply_pause_audio()


## Requests a pause (the next applied frame carries exactly one pause bit so
## the native session toggles its sub-state). Pairs with resume_game().
func pause_game() -> void:
	if paused:
		return
	_pause_toggle_pulse = true
	set_paused(true)


## Requests a resume (one pause bit on the next frame clears the native
## session sub-state). Pairs with pause_game() or a key-driven pause.
func resume_game() -> void:
	if not paused:
		return
	close_save_load_menu()
	_pause_toggle_pulse = true
	set_paused(false)


## The deterministic pause gate applied to one sampled frame. The pause bit's
## rising edge toggles `paused`; while paused the bridge has already zeroed the
## axes/actions (jc_pause survives as the session control bit). The returned
## frame carries the pause bit on exactly the toggle tick so the native
## session's edge detector flips in lockstep with this gate.
func apply_pause_input(frame: Dictionary) -> Dictionary:
	var actions: int = int(frame.get("actions", 0))
	var pause_held: bool = (actions & PAUSE_ACTION_BIT) != 0
	var edge: bool = pause_held and not _pause_held_last
	_pause_held_last = pause_held
	var toggle: bool = false
	if _pause_toggle_pulse:
		_pause_toggle_pulse = false
		toggle = not save_load_modal_open
	elif edge and not save_load_modal_open:
		toggle = true
		set_paused(not paused)
	var result: Dictionary = frame.duplicate()
	var result_actions: int = actions
	if paused or save_load_modal_open:
		result["move_x"] = 0.0
		result["move_z"] = 0.0
		result["look_pitch"] = 0.0
		result["look_yaw"] = 0.0
		result_actions = actions & PAUSE_ACTION_BIT
	if toggle:
		result_actions |= PAUSE_ACTION_BIT
	else:
		result_actions &= ~PAUSE_ACTION_BIT
	result["actions"] = result_actions
	return result


## True when the last phase-12 snapshot reports the native pause sub-state.
func _session_paused() -> bool:
	return (int(last_snapshot.get("substates", 0)) & SESSION_SUBSTATE_PAUSED) != 0


## Presents the current pause state on the menu (built lazily).
func _sync_pause_presentation() -> void:
	var menu := _ensure_pause_menu()
	if menu != null:
		menu.set_paused(paused)


## Native optional audio duck: lowers the W10 Music bus while paused and
## restores the saved volume on resume (no decoded pause-audio rule exists).
func _apply_pause_audio() -> void:
	var index: int = AudioServer.get_bus_index("Music")
	if paused and not _music_ducked:
		if index < 0:
			return
		_music_volume_before_pause = AudioServer.get_bus_volume_db(index)
		AudioServer.set_bus_volume_db(index, _music_volume_before_pause + PAUSE_MUSIC_DUCK_DB)
		_music_ducked = true
	elif not paused and _music_ducked:
		if index >= 0:
			AudioServer.set_bus_volume_db(index, _music_volume_before_pause)
		_music_ducked = false


## Clears the pause gate state (re-initialize / shutdown). Restores the duck.
func _reset_pause_state() -> void:
	if _music_ducked:
		var index: int = AudioServer.get_bus_index("Music")
		if index >= 0:
			AudioServer.set_bus_volume_db(index, _music_volume_before_pause)
	_music_ducked = false
	paused = false
	_pause_held_last = false
	_pause_toggle_pulse = false
	if input_bridge != null:
		input_bridge.gated = false


func _on_pause_resume_requested() -> void:
	resume_game()


## Quit-to-desktop from the pause menu (the only in-game quit). Emits the
## report first; a real run in the tree then quits.
func _on_pause_quit_requested() -> void:
	request_quit_to_desktop()


## Emits quit_requested and quits the tree when inside one. Returns whether a
## tree quit was issued (false in headless tests that are not in a tree).
func request_quit_to_desktop() -> bool:
	quit_requested.emit()
	if is_inside_tree():
		get_tree().quit()
		return true
	return false


## The shared transition fade controller (created on first request).
func _ensure_transition_fade() -> JCTransitionFade:
	if transition_fade == null:
		transition_fade = JCTransitionFade.new()
	return transition_fade


## Starts a fade to black over `ticks` fixed ticks (0 = instant cut).
func fade_to_black(ticks: int = TRANSITION_FADE_TICKS) -> void:
	_ensure_transition_fade().fade_in(ticks)


## Starts a fade from black over `ticks` fixed ticks (0 = instant clear).
func fade_from_black(ticks: int = TRANSITION_FADE_TICKS) -> void:
	_ensure_transition_fade().fade_out(ticks)


## Current transition alpha (0 clear .. 1 black; 0 without a controller).
func transition_fade_alpha() -> float:
	return transition_fade.alpha if transition_fade != null else 0.0


## True while a transition fade still has ticks to consume.
func _transition_fade_active() -> bool:
	return transition_fade != null and transition_fade.active()


## True while the snapshot carries an active sequencer fade (that overlay wins
## over the transition fade while it runs).
func _sequence_fade_active() -> bool:
	var sequence: Variant = last_snapshot.get("sequence", null)
	if not (sequence is Dictionary):
		return false
	var fade: Variant = (sequence as Dictionary).get("fade", null)
	return bool((sequence as Dictionary).get("active", false)) \
			and fade is Dictionary and bool((fade as Dictionary).get("active", false))


## One fixed tick of the W11.3 overlays: transition fade, then loading fade.
func _drive_overlays() -> void:
	_drive_transition_fade()
	if loading_layer != null and is_instance_valid(loading_layer):
		loading_layer.advance(1)


## Advances the transition fade one tick and applies it to the W9.2 blackscreen
## element (the decoded full-screen rect). The sequencer fade wins while it is
## active (its own timeline is authoritative then).
func _drive_transition_fade() -> void:
	if transition_fade == null:
		return
	if _sequence_fade_active():
		return
	if transition_fade.active():
		transition_fade.advance(1)
	_apply_transition_fade()


func _apply_transition_fade() -> void:
	var hud := _ensure_hud()
	if hud == null:
		return
	hud.set_fade(transition_fade.alpha, transition_fade.alpha > 0.0)


## --- W5.4: sequencer camera override + screen fade -------------------------------
## Presentation only: reads the phase-12 snapshot, never mutates simulation.
## The .seq timeline itself runs in the session (C++); this driver only applies
## the camera matrix and the fade alpha. Headless-safe (no DisplayServer calls).

## Applies the snapshot's sequencer presentation. Inactive sequences hide the
## fade overlay and leave the camera to the W4.2 rig; an active sequence may
## override the camera and/or drive the fade.
func apply_sequencer_presentation(snapshot: Dictionary) -> void:
	var sequence: Dictionary = snapshot.get("sequence", {})
	var active: bool = bool(sequence.get("active", false))
	_apply_sequence_fade(sequence.get("fade", {}), active)
	if not active:
		return
	var camera_state: Dictionary = sequence.get("camera", {})
	if bool(camera_state.get("valid", false)):
		_apply_sequence_camera(camera_state)


## Applies the fade request: a full-rect black ColorRect over the HUD, alpha 0
## (clear) .. 1 (fully black). Inactive hides the overlay. Guarded: without a
## HUD layer (tests/bare root) there is nowhere to attach it.
func _apply_sequence_fade(fade: Dictionary, sequence_active: bool) -> void:
	var active: bool = sequence_active and bool(fade.get("active", false))
	if not active:
		# The W11.3 transition fade may own the same blackscreen rect; the
		# sequencer only clears it when no transition is running.
		if sequence_fade_rect != null and not _transition_fade_active():
			sequence_fade_rect.visible = false
		return
	var hud := _ensure_hud()
	if hud == null:
		return
	sequence_fade_rect = hud.fade_rect()
	hud.set_fade(float(fade.get("alpha", 0.0)), true)


## Applies the decoded Matrix4x3 camera override. The authored text is four
## rows of three; jcause N9.15 reads the basis as columns (column 1 right,
## column 2 up, column 3 forward) and the fourth row as the eye in original
## world coordinates. Godot cameras look down -Z, so the basis' third axis is
## the negated forward column. Labelled native conversion (the original
## projection/FOV is not decoded).
func _apply_sequence_camera(camera_state: Dictionary) -> void:
	if camera == null:
		return
	var matrix: PackedFloat32Array = camera_state.get("matrix", PackedFloat32Array())
	if matrix.size() != 12:
		return
	var right := Vector3(matrix[0], matrix[3], matrix[6])
	var up := Vector3(matrix[1], matrix[4], matrix[7])
	var forward := Vector3(matrix[2], matrix[5], matrix[8])
	var eye := Vector3(matrix[9], matrix[10], matrix[11])
	if forward.length_squared() < 0.000001:
		return
	camera.global_transform = Transform3D(Basis(right, up, -forward), eye)


## Drops the sequencer fade reference (owned by the HudLayer tree).
func _free_sequence_visuals() -> void:
	sequence_fade_rect = null


## Frees the canopy instance only (build_canopy rebuilds through it).
func _free_canopy() -> void:
	if canopy_instance != null:
		canopy_instance.free()
	canopy_instance = null
	canopy_report = {}
	_canopy_build_attempted = false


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
	# W14.12 (C1): the mission world assembly's source origin gives the water
	# clipmap its scene-local mask frame (the reference A1M1 origin Y is
	# 74.217 -> scene level -4.217; this assembly reports its own measured
	# origin). Without it the global sea level is the fallback (origin 0).
	var scene_origin: Variant = result.get("scene_origin", Vector3.ZERO)
	if scene_origin is Vector3:
		water_scene_origin_y = (scene_origin as Vector3).y
	_update_water_clipmap(true)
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
	# W13.1: batch the world's static prop nodes once the world is attached.
	# Presentation only: the session state (and its hash) is untouched.
	_build_prop_batching(root)
	# C2: the attached world feeds the projected-mask casters (when the A/B
	# mask is on). Presentation only: the simulation hash is recorded around
	# the rebuild and never moves.
	if shadow_enabled:
		_rebuild_shadow_casters()
	return result


## --- W11.2: front-end menu layer + W11.5 mission result ----------------------
## The front end is the menu surface of the original game (frontend_pc.bl pages
## joined with frontend.csv through the bridge's frontend_plan report). It is
## separate from the W11.3 in-game pause overlay and the W11.6 modal: this one
## owns the Main/Options/SaveLoad/Missions/settings pages and the mission
## complete/fail screens. Every hook is guarded: without the extension the
## menu runs on its labelled native fallback table, and no call crashes.

## The node that owns the front end: MenuLayer when the scene has one, else
## this root (bare-root tests).
func _menu_parent() -> Node:
	if menu_layer != null:
		return menu_layer
	return self


## The front-end menu, created lazily (frontend_menu.gd).
func _ensure_frontend_menu() -> JCFrontendMenu:
	if frontend_menu != null and is_instance_valid(frontend_menu):
		return frontend_menu
	var menu := JCFrontendMenu.new()
	menu.name = FRONTEND_MENU_NODE_NAME
	_menu_parent().add_child(menu)
	menu.ensure_built()
	menu.play_requested.connect(_on_frontend_play_requested)
	menu.continue_requested.connect(_on_frontend_continue_requested)
	menu.quit_requested.connect(_on_frontend_quit_requested)
	menu.mission_requested.connect(_on_frontend_mission_requested)
	menu.slot_save_requested.connect(_on_frontend_slot_save_requested)
	menu.slot_load_requested.connect(_on_frontend_slot_load_requested)
	menu.setting_adjusted.connect(_on_frontend_setting_adjusted)
	menu.settings_reset.connect(_on_frontend_settings_reset)
	menu.hud_toggled.connect(_on_frontend_hud_toggled)
	menu.retry_requested.connect(_on_frontend_retry_requested)
	menu.next_mission_requested.connect(_on_frontend_next_mission_requested)
	menu.result_continue_requested.connect(_on_frontend_result_continue_requested)
	frontend_menu = menu
	return frontend_menu


## Frees the front-end menu. Safe when none exists.
func _free_frontend_menu() -> void:
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.free()
	frontend_menu = null
	frontend_settings_loaded = false
	active_mission_id = ""
	_mission_result_shown = false


## Creates and opens the front end (boot / return from a mission).
func _create_frontend() -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	refresh_frontend_data()
	menu.open()


## Reloads the plan, art and runtime rows into the menu (guarded bridge calls).
func refresh_frontend_data() -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	var plan: Dictionary = {}
	var art: Dictionary = {}
	if game_bridge != null:
		if game_bridge.has_method("frontend_plan"):
			plan = game_bridge.frontend_plan()
		if game_bridge.has_method("frontend_art"):
			art = game_bridge.frontend_art()
	menu.configure(plan, art)
	_refresh_frontend_runtime_data()
	_ensure_frontend_settings_loaded()


## Reloads the mission and slot rows (the bridge's deterministic lists).
func _refresh_frontend_runtime_data() -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	var mission_rows: Array = []
	if game_bridge != null and game_bridge.has_method("list_missions"):
		for mission_id: Variant in game_bridge.list_missions():
			mission_rows.append(str(mission_id))
	menu.set_missions(mission_rows)
	var slot_rows: Array = []
	if game_bridge != null and game_bridge.has_method("list_slots"):
		var listing: Dictionary = game_bridge.list_slots()
		var entries: Variant = listing.get("entries", [])
		if entries is Array:
			slot_rows = entries
	menu.set_slots(slot_rows)
	menu.set_can_continue(not slot_rows.is_empty())


## Leaves the current flow state for a mission start: Boot -> FrontEnd, or
## Complete/Failed -> FrontEnd. Playing keeps its state (a mission start is
## rejected there by the session, never forced).
func _frontend_prepare_flow() -> void:
	if game_bridge == null:
		return
	var flow: String = str(game_bridge.flow_state())
	if flow == "boot":
		game_bridge.menu_action("boot_complete")
	elif flow == "complete" or flow == "failed":
		game_bridge.menu_action("to_front_end")


## Starts one mission from the front end (Play/Retry/Next/mission row).
func _start_frontend_mission(mission_id: String) -> void:
	if game_bridge == null or mission_id.is_empty():
		return
	_frontend_prepare_flow()
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.hide_mission_result()
		frontend_menu.close()
	begin_mission(mission_id)


func _on_frontend_play_requested() -> void:
	var mission_ids: PackedStringArray = PackedStringArray()
	if game_bridge != null and game_bridge.has_method("list_missions"):
		mission_ids = game_bridge.list_missions()
	if mission_ids.is_empty():
		if frontend_menu != null:
			frontend_menu.set_notice("NO MISSIONS REGISTERED")
		return
	_start_frontend_mission(str(mission_ids[0]))


func _on_frontend_continue_requested() -> void:
	_load_frontend_slot(-1)


func _on_frontend_slot_load_requested(slot: int) -> void:
	_load_frontend_slot(slot)


## Loads one slot (slot < 0: the first listed occupied slot). The front end
## closes on success and keeps the notice on a structured error.
func _load_frontend_slot(slot: int) -> void:
	if game_bridge == null or not game_bridge.has_method("load_slot"):
		return
	var target: int = slot
	if target < 0:
		var listing: Dictionary = game_bridge.list_slots()
		var entries: Variant = listing.get("entries", [])
		if not (entries is Array) or (entries as Array).is_empty():
			if frontend_menu != null:
				frontend_menu.set_notice("NO SAVES")
			return
		target = int((entries as Array)[0].get("slot", 0))
	_frontend_prepare_flow()
	var loaded: Dictionary = game_bridge.load_slot(target)
	if loaded.get("disposition", "") == "ok":
		if frontend_menu != null and is_instance_valid(frontend_menu):
			frontend_menu.close()
		active_mission_id = str(loaded.get("mission", active_mission_id))
		_mission_result_shown = false
	else:
		if frontend_menu != null:
			frontend_menu.set_notice("LOAD FAILED: %s" % str(loaded.get("error", {})))
	_refresh_frontend_runtime_data()


func _on_frontend_slot_save_requested(slot: int) -> void:
	if game_bridge == null or not game_bridge.has_method("save_slot"):
		return
	var saved: Dictionary = game_bridge.save_slot(slot, "FRONTEND")
	if frontend_menu != null and saved.get("disposition", "") != "ok":
		frontend_menu.set_notice("SAVE FAILED: %s" % str(saved.get("error", {})))
	_refresh_frontend_runtime_data()


func _on_frontend_mission_requested(mission_id: String) -> void:
	_start_frontend_mission(mission_id)


func _on_frontend_quit_requested() -> void:
	request_quit_to_desktop()


func _on_frontend_setting_adjusted(setting_id: int, delta: int) -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	var model := menu.settings_model()
	var item: Dictionary = model.item_for_setting(setting_id)
	if item.is_empty():
		return
	_apply_frontend_setting(str(item.get("key", "")))
	_save_frontend_settings()
	if debug_log != null:
		debug_log.info("frontend setting %d adjusted by %d -> %s" % [
			setting_id, delta, str(model.value_text(str(item.get("key", "")))),
		])


func _on_frontend_settings_reset(page: String) -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	var model := menu.settings_model()
	for entry: Variant in model.page_items(page):
		_apply_frontend_setting(str((entry as Dictionary).get("key", "")))
	_apply_frontend_hud_master()
	_save_frontend_settings()
	if debug_log != null:
		debug_log.info("frontend settings page '%s' reset to defaults" % page)


func _on_frontend_hud_toggled(enabled: bool) -> void:
	frontend_hud_enabled = enabled
	_apply_frontend_hud_master()
	_save_frontend_settings()
	if debug_log != null:
		debug_log.info("frontend HUD master %s" % ("on" if enabled else "off"))


## Loads the user:// settings profile once per front-end lifetime and applies
## every mapped value. A missing profile keeps the model defaults.
func _ensure_frontend_settings_loaded() -> void:
	if frontend_settings_loaded:
		return
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	frontend_settings_loaded = true
	menu.load_settings()
	for key: String in menu.settings_model().items:
		_apply_frontend_setting(key)
	frontend_hud_enabled = menu.hud_on
	_apply_frontend_hud_master()


## Applies the HUD master switch to the HUD layer directly (the command-state
## flag is re-applied separately and is ANDed with the master switch).
func _apply_frontend_hud_master() -> void:
	if hud_control == null:
		return
	if frontend_hud_enabled:
		hud_control.show_hud()
	else:
		hud_control.hide_hud()


## Persists the model to user://settings.cfg (never the installation).
func _save_frontend_settings() -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	if not menu.save_settings() and debug_log != null:
		debug_log.info("frontend settings not saved: %s" % menu.settings_model().last_error)


## Applies one model item to its native consumer (the mapping is native, see
## frontend_settings.gd APPLY_TARGETS).
func _apply_frontend_setting(key: String) -> void:
	var menu := _ensure_frontend_menu()
	if menu == null:
		return
	var model := menu.settings_model()
	var item: Dictionary = model.item(key)
	if item.is_empty():
		return
	var value: Variant = model.value_of(key)
	var target := str(item.get("apply", {}).get("target", ""))
	match target:
		"hud":
			frontend_hud_enabled = int(value) >= 1
			menu.set_hud_on(frontend_hud_enabled)
		"audio_sfx":
			_set_audio_bus_fraction("SFX", float(value))
		"audio_music":
			_set_audio_bus_fraction("Music", float(value))
		"audio_dialogue":
			_set_audio_bus_fraction("Dialogue", float(value))
		"lod_scale":
			frontend_lod_scale = model.lod_distance_scale(int(value))
			if prop_batch_layer != null:
				prop_batch_layer.set_lod_distance_scale(frontend_lod_scale)
		"shadow":
			set_shadow_enabled(model.shadow_enabled(int(value)))


## Sets one audio bus gain from a 0..1 fraction (guarded: the buses exist only
## after the W10 audio bridge attaches).
func _set_audio_bus_fraction(bus_name: String, fraction: float) -> bool:
	var index := AudioServer.get_bus_index(bus_name)
	if index < 0:
		return false
	var clamped := clampf(fraction, 0.0, 1.0)
	AudioServer.set_bus_mute(index, clamped <= 0.0)
	AudioServer.set_bus_volume_db(index, linear_to_db(maxf(clamped, 0.001)))
	return true


func _on_frontend_retry_requested() -> void:
	_start_frontend_mission(active_mission_id)


func _on_frontend_next_mission_requested() -> void:
	if frontend_menu == null:
		return
	_start_frontend_mission(frontend_menu.result_next_mission())


func _on_frontend_result_continue_requested() -> void:
	if game_bridge != null:
		game_bridge.menu_action("to_front_end")
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.hide_mission_result()
		frontend_menu.show_page("main")
		frontend_menu.open()


## W11.5: once the mission outcome is complete/failed, ask the session for the
## matching flow event and show the result screen exactly once per mission.
func _update_mission_result() -> void:
	if frontend_menu == null or game_bridge == null:
		return
	var mission: Variant = last_snapshot.get("mission", null)
	var outcome: String = ""
	if mission is Dictionary:
		outcome = str(mission.get("outcome_name", ""))
	var flow: String = str(game_bridge.flow_state())
	if flow == "playing" and (outcome == "complete" or outcome == "failed"):
		game_bridge.menu_action("mission_complete" if outcome == "complete" else "mission_failed")
		flow = str(game_bridge.flow_state())
	if (flow != "complete" and flow != "failed") or _mission_result_shown:
		return
	_mission_result_shown = true
	var next_id: String = ""
	if game_bridge.has_method("list_missions") and not active_mission_id.is_empty():
		var ids: PackedStringArray = game_bridge.list_missions()
		if ids.size() > 0:
			next_id = str(game_bridge.frontend_next_mission(ids, active_mission_id))
	frontend_menu.show_mission_result(flow, active_mission_id, next_id)


## Starts one mission end to end (W1.4/W1.6 shell driver): starts the
## registered mission on the bridge, moves the flow Loading -> Playing,
## builds the mission world under World3D and realizes the pending spawns
## (the session's spawn sink report tail) under the mission world root.
## Every step is guarded: a rejection stops the sequence with the bridge's
## structured Dictionary (never a crash, never a partial silent state).
## W11.3: the loading overlay brackets the load (fades out on later ticks).
func begin_mission(mission_id: String) -> Dictionary:
	# W11.2/W11.5: a started mission owns the screen: the front end and the
	# previous result screen close, and the retry/next bookkeeping resets.
	active_mission_id = mission_id
	_mission_result_shown = false
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.hide_mission_result()
		frontend_menu.close()
	# W11.3: the loading overlay covers the synchronous load; it fades out on
	# the following fixed ticks once the mission world is attached.
	begin_loading("Mission %s" % mission_id, 4)
	var failure := {"disposition": "error", "error": {"reason": "mission start unavailable"}}
	if game_bridge == null:
		if debug_log != null:
			debug_log.warn("mission start skipped: bridge unavailable (mission %s)" % mission_id)
		finish_loading()
		return failure
	set_loading_progress(1, 4)
	var started: Dictionary = game_bridge.start_mission(mission_id)
	if started.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("mission start rejected: %s" % str(started.get("error", {})))
		finish_loading()
		return started
	# W14.24: register the mission's converted movies under their VM subjects
	# before the first command-state drive can request one.
	var movies: Dictionary = register_mission_movies(mission_id)
	if String(movies.get("disposition", "")) == "error" and debug_log != null:
		debug_log.warn("mission movies not registered: %s" % str(movies.get("error", {})))
	set_loading_progress(2, 4)
	var entered: Dictionary = game_bridge.menu_action("loading_complete")
	if entered.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("mission flow entering playing rejected: %s" % str(entered.get("error", {})))
		finish_loading()
		return entered
	var world: Dictionary = build_mission_world(mission_id)
	set_loading_progress(3, 4)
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
		# W6.3: index the realized actor nodes for the destroyed-actor swap.
		_index_realized_actors(spawns)
		# C2: realized agents/vehicles join the projected-mask caster set
		# (presentation only; no simulation hash change).
		if shadow_enabled:
			_rebuild_shadow_casters()
	elif debug_log != null:
		debug_log.warn("spawn realization skipped: bridge lacks realize_pending_spawns")
	set_loading_progress(4, 4)
	finish_loading()
	return {"disposition": "ok", "start": started, "world": world, "spawns": spawns}


## Frees the current mission world (if any). Node.free() detaches a parented
## root first, so this is safe whether the root rides under World3D (the
## scene tree) or stays unparented (no World3D node); after the call the
## scene tree owns nothing of the old mission world. The W1.5 streaming stack
## is stopped FIRST (it frees its chunk nodes against the parent root — a
## freed parent would leave dangling node pointers).
func _free_mission_world() -> void:
	_stop_streaming()
	# The batch layer rides under the mission world root: drop the references
	# before the root is freed (the root owns and frees the layer's nodes).
	prop_batch_layer = null
	prop_batching_report = {}
	_actor_nodes_by_spawn.clear()
	_destroyed_labels.clear()
	_last_destroyed_index = -1
	if mission_world_root != null:
		mission_world_root.free()
		mission_world_root = null
	mission_world_report = {}
	# W14.12: back to the global sea level fallback for the mask frame.
	water_scene_origin_y = 0.0
	_update_water_clipmap(true)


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


## --- W13.1: static prop batching ----------------------------------------------
## Batches the mission world's static prop nodes (the WorldInstance_* children
## the world assembler created) through the prop batch layer: one
## MultiMeshInstance3D per shared mesh family and LOD level, in the
## deterministic plan order. Actor gameplay nodes (spawn bridge outcomes) are
## never passed here: they keep their individual nodes for AI/physics.
## Presentation only: nothing in this path touches the session, so the
## simulation hash is unchanged by batching on/off. Guarded: without candidate
## nodes the layer is not created and the report stays empty.
func _build_prop_batching(root: Node3D) -> void:
	if root == null:
		return
	var candidates: Array = []
	for child: Node in root.get_children():
		if child is MeshInstance3D and String(child.name).begins_with("WorldInstance_"):
			candidates.append(child)
	if candidates.is_empty():
		return
	var anchor := Vector3.ZERO
	if player_rig != null:
		anchor = player_rig.global_position
	elif camera != null:
		anchor = camera.global_position
	var layer: Node3D = JCPropBatchLayer.new()
	layer.name = PROP_BATCH_LAYER_NODE_NAME
	root.add_child(layer)
	layer.set_lod_distance_scale(frontend_lod_scale)
	prop_batch_layer = layer
	prop_batching_report = layer.build_from_nodes(candidates, anchor, {
		"game_bridge": game_bridge,
		"parent": layer,
		# The decode is tiny and the attach is main-thread either way; the
		# async path is exercised by the tests (bit-identical by contract).
		"async_decode": false,
		"hide_sources": true,
	})
	if debug_log != null:
		var census: Dictionary = prop_batching_report.get("node_census", {})
		debug_log.info("prop batching (families %s, batches %s, instances %s, hash %s)" % [
			str((prop_batching_report.get("families", []) as Array).size()),
			str(prop_batching_report.get("batch_count", 0)),
			str(census.get("multimesh_instances", 0)),
			str(prop_batching_report.get("plan_hash", 0)),
		])


## W13.1 diagnostics: the last prop batching report (empty before a mission
## world or without candidates).
func prop_batching_stats() -> Dictionary:
	return prop_batching_report


## --- W9.1: HUD art/font resources -----------------------------------------------
## Loads the decoded HUD textures and bitmap fonts through
## JCGameBridge.hud_art() (placeholders on a miss). Data only: W9.2 builds the
## HudLayer nodes from these resources. Guarded: without the extension or an
## installation the dictionary stays empty.
func _load_hud_art() -> void:
	hud_art = {}
	if game_bridge == null:
		return
	if not game_bridge.has_method("hud_art"):
		return
	var result: Dictionary = game_bridge.hud_art()
	if String(result.get("disposition", "skipped")) == "skipped":
		return
	hud_art = result


## The decoded HUD texture for an authored art name, or null (W9.2 consumers
## fall back to a labelled placeholder themselves).
func hud_texture(art_name: String) -> Texture2D:
	var textures: Dictionary = hud_art.get("textures", {})
	return textures.get(art_name, null) as Texture2D


## The decoded bitmap font for a family ("font_hud_medium"/"font_pda_small"),
## or null (Godot's default font is the documented fallback).
func hud_font(family: String) -> Font:
	var fonts: Dictionary = hud_art.get("fonts", {})
	return fonts.get(family, null) as Font


## W9.2: the HUD node layer under the scene's HudLayer CanvasLayer, built
## lazily on the first HUD update (idempotent). Without a HudLayer CanvasLayer
## (bare-root test pattern) this returns null and every caller is a guarded
## no-op. Art/font resources from hud_art are handed to the layer; a missing
## resource is a labelled fallback inside hud_layer.gd, never a crash.
func _ensure_hud() -> JCHudLayer:
	if hud_layer == null:
		return null
	if hud_control != null and is_instance_valid(hud_control) and hud_control.get_parent() == hud_layer:
		return hud_control
	_free_hud()
	var layer := JCHudLayer.new()
	layer.name = HUD_ROOT_NODE_NAME
	layer.art_textures = hud_art.get("textures", {})
	layer.fonts = hud_art.get("fonts", {})
	hud_layer.add_child(layer)
	layer.ensure_built()
	layer.apply_layout(_hud_viewport_size())
	hud_control = layer
	return hud_control


## W9.2: frees the HUD node tree and the legacy label references into it.
func _free_hud() -> void:
	if hud_control != null and is_instance_valid(hud_control):
		hud_control.free()
	hud_control = null
	mission_hud = null
	flight_hud = null
	command_hud = null
	sequence_fade_rect = null


## The HUD layout viewport: the live viewport when the scene is in a tree,
## otherwise the 1280x720 project design size (the decoded panel table).
func _hud_viewport_size() -> Vector2i:
	if hud_layer != null and hud_layer.is_inside_tree():
		var size := hud_layer.get_viewport().get_visible_rect().size
		if size.x > 0.0 and size.y > 0.0:
			return Vector2i(size)
	return Vector2i(1280, 720)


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


## --- W11.6: save/load slots + modal --------------------------------------------
## The slot home is a user:// directory (never the installation). The bridge owns
## the file layer; this root owns the presentation/gating:
##   - open_save_load_menu() engages the pause gate and the save_load_modal
##     sub-state, lists the slots and shows the modal;
##   - Save / Load / Delete forward to JCGameBridge and refresh the list;
##   - a Load runs inside the W11.3 loading bracket + fade;
##   - a checkpoint serviced by the mission VM is persisted to the autosave slot.
## No wall clock is read anywhere in this path.

## Hands the bridge its slot directory (default: the globalized user:// path).
## Guarded: without the extension nothing happens.
func configure_save_directory(path: String = "") -> Dictionary:
	if path.is_empty():
		path = ProjectSettings.globalize_path(SAVE_DIRECTORY)
	if game_bridge == null or not game_bridge.has_method("configure_save_directory"):
		return {"disposition": "skipped", "directory": path, "error": {}}
	return game_bridge.configure_save_directory(path)


## Persists a newly serviced checkpoint to the autosave slot. Returns true when
## a save ran. Called once per successful step; the checkpoint count is the
## snapshot read-out (the VM capture_checkpoint path already serviced it).
func maybe_autosave_checkpoint() -> bool:
	var served: int = int(last_snapshot.get("checkpoints_served", 0))
	if served <= last_checkpoints_served:
		return false
	last_checkpoints_served = served
	if game_bridge == null or not game_bridge.has_method("save_slot"):
		return false
	var result: Dictionary = game_bridge.save_slot(AUTOSAVE_SLOT, "AUTOSAVE")
	return result.get("disposition", "") == "ok"


## The modal save/load menu, created lazily (save_load_menu.gd).
func _ensure_save_load_menu() -> JCSaveLoadMenu:
	if save_load_menu != null and is_instance_valid(save_load_menu):
		return save_load_menu
	var menu := JCSaveLoadMenu.new()
	menu.name = SAVE_LOAD_MENU_NODE_NAME
	_overlay_parent().add_child(menu)
	menu.ensure_built()
	menu.save_requested.connect(_on_save_slot_requested)
	menu.load_requested.connect(_on_load_slot_requested)
	menu.delete_requested.connect(_on_delete_slot_requested)
	menu.closed.connect(_on_save_load_closed)
	save_load_menu = menu
	return save_load_menu


## Frees the modal menu. Safe when none exists.
func _free_save_load_menu() -> void:
	if save_load_menu != null and is_instance_valid(save_load_menu):
		save_load_menu.free()
	save_load_menu = null
	save_load_modal_open = false


## Opens the modal: engages the pause gate, mirrors the save_load_modal
## sub-state to the session (when the bridge exposes set_substates), lists the
## slots and shows the menu above every other overlay.
func open_save_load_menu() -> void:
	var menu := _ensure_save_load_menu()
	if menu == null:
		return
	save_load_modal_open = true
	set_paused(true)
	_sync_save_load_native_substate(true)
	var parent := menu.get_parent()
	if parent != null:
		parent.move_child(menu, parent.get_child_count() - 1)
	menu.open()
	refresh_save_slots()


## Closes the modal (the pause menu stays open behind it; the gate stays on).
func close_save_load_menu() -> void:
	save_load_modal_open = false
	_sync_save_load_native_substate(false)
	if save_load_menu != null and is_instance_valid(save_load_menu):
		save_load_menu.close()


## Mirrors the native save_load_modal sub-state bit. Guarded: a bridge without
## set_substates (or no bridge) keeps the pure-GDScript gate only.
func _sync_save_load_native_substate(active: bool) -> void:
	if game_bridge == null or not game_bridge.has_method("set_substates"):
		return
	var mask: int = int(last_snapshot.get("substates", 0))
	if active:
		mask |= SESSION_SUBSTATE_SAVE_LOAD
	else:
		mask &= ~SESSION_SUBSTATE_SAVE_LOAD
	game_bridge.set_substates(mask)


## Refreshes the modal's slot rows from the bridge listing. Returns the rows
## (empty without the extension or on a rejected listing).
func refresh_save_slots() -> Array:
	if game_bridge == null or not game_bridge.has_method("list_slots"):
		return []
	var result: Dictionary = game_bridge.list_slots()
	if result.get("disposition", "") != "ok":
		if debug_log != null:
			debug_log.warn("slot listing rejected: %s" % str(result.get("error", {})))
		return []
	var slots: Array = result.get("slots", [])
	if save_load_menu != null and is_instance_valid(save_load_menu):
		save_load_menu.set_slots(slots)
	return slots


## Logs one rejected slot action (the modal keeps the previous rows).
func _report_slot_result(action: String, result: Dictionary) -> void:
	if result.get("disposition", "") == "ok":
		return
	if debug_log != null:
		debug_log.warn("save slot %s rejected: %s" % [action, str(result.get("error", {}))])


func _on_save_slot_requested(slot: int) -> void:
	if game_bridge == null or not game_bridge.has_method("save_slot"):
		return
	var result: Dictionary = game_bridge.save_slot(slot)
	_report_slot_result("save", result)
	refresh_save_slots()


## Loads one slot inside the W11.3 loading bracket (begin -> finish fade).
func _on_load_slot_requested(slot: int) -> void:
	if game_bridge == null or not game_bridge.has_method("load_slot"):
		return
	begin_loading("LOADING SLOT %d" % slot, 1)
	var result: Dictionary = game_bridge.load_slot(slot)
	set_loading_progress(1, 1)
	finish_loading()
	_report_slot_result("load", result)
	if result.get("disposition", "") != "ok":
		return
	if game_bridge.has_method("snapshot"):
		last_snapshot = game_bridge.snapshot()
	last_checkpoints_served = int(last_snapshot.get("checkpoints_served", 0))
	refresh_save_slots()


func _on_delete_slot_requested(slot: int) -> void:
	if game_bridge == null or not game_bridge.has_method("delete_slot"):
		return
	var result: Dictionary = game_bridge.delete_slot(slot)
	_report_slot_result("delete", result)
	refresh_save_slots()


## The modal's Close signal: clear the sub-state mirror (the pause gate stays
## engaged because the pause menu is still open).
func _on_save_load_closed() -> void:
	save_load_modal_open = false
	_sync_save_load_native_substate(false)


## The pause menu's Save/Load action: open the modal (the pause gate is
## already engaged).
func _on_pause_save_load_requested() -> void:
	open_save_load_menu()


## --- W2.9 frame-4230 capture mode -----------------------------------------


## Parses the frame-4230 flags out of a user-arg list (the args after `--`).
## Unknown args are ignored (the normal game flags share the same list).
## Sub-options use the `=` form; `--frame4230 PATH` also takes a bare path.
## Pure: no engine state, identical input -> identical Dictionary.
static func parse_frame4230_capture_args(args: PackedStringArray) -> Dictionary:
	var options: Dictionary = {
		"enabled": false,
		"output": FRAME4230_DEFAULT_OUTPUT,
		"mission": "",
		"warmup": FRAME4230_DEFAULT_WARMUP,
		"minimap": false,
		"minimap_bake": false,
		"size": FRAME4230_DEFAULT_SIZE,
		"hide_hud": true,
		"hide_player": true,
		"mask_output": "",
	}
	var index: int = 0
	while index < args.size():
		var arg: String = args[index]
		if arg == FRAME4230_FLAG:
			options["enabled"] = true
			if index + 1 < args.size() and not args[index + 1].begins_with("--"):
				options["output"] = args[index + 1]
				index += 1
		elif arg.begins_with(FRAME4230_FLAG + "="):
			options["enabled"] = true
			var value: String = arg.substr(FRAME4230_FLAG.length() + 1)
			if not value.is_empty():
				options["output"] = value
		elif arg.begins_with("--frame4230-mission="):
			options["mission"] = arg.substr("--frame4230-mission=".length())
		elif arg.begins_with("--frame4230-warmup="):
			options["warmup"] = maxi(0, arg.substr("--frame4230-warmup=".length()).to_int())
		elif arg.begins_with("--frame4230-size="):
			var size := _parse_frame4230_size(arg.substr("--frame4230-size=".length()))
			if size.x > 0 and size.y > 0:
				options["size"] = size
		elif arg == "--frame4230-keep-hud":
			options["hide_hud"] = false
		elif arg == "--frame4230-minimap":
			options["minimap"] = true
			options["hide_hud"] = false
		elif arg == "--frame4230-minimap-bake":
			options["minimap"] = true
			options["minimap_bake"] = true
			options["hide_hud"] = false
		elif arg == "--frame4230-keep-player":
			options["hide_player"] = false
		elif arg == FRAME4230_MASK_FLAG:
			options["mask_output"] = FRAME4230_MASK_DEFAULT_OUTPUT
		elif arg.begins_with(FRAME4230_MASK_FLAG + "="):
			var mask_value: String = arg.substr(FRAME4230_MASK_FLAG.length() + 1)
			if not mask_value.is_empty():
				options["mask_output"] = mask_value
		index += 1
	return options


## "WxH" -> Vector2i; malformed input -> (0, 0) (the caller keeps the default).
static func _parse_frame4230_size(text: String) -> Vector2i:
	var parts := text.split("x")
	if parts.size() != 2:
		return Vector2i.ZERO
	return Vector2i(parts[0].to_int(), parts[1].to_int())


## Starts capture from _ready when the flags are present (or when the
## standalone tools/capture_frame4230.gd driver forced it before the node
## entered the tree).
func _maybe_start_frame4230_capture() -> void:
	var options := parse_frame4230_capture_args(OS.get_cmdline_user_args())
	if frame4230_capture_forced:
		options["enabled"] = true
	if not bool(options.get("enabled", false)):
		return
	start_frame4230_capture(options, true)


## Sets up capture and returns the preparation report. quit_when_done is
## false in tests: the headless skip must not quit the test tree.
func start_frame4230_capture(options: Dictionary, quit_when_done: bool = true) -> Dictionary:
	var prepared := prepare_frame4230_capture(options)
	if prepared.get("disposition", "") != "ready":
		print(str(prepared.get("label", "frame4230 capture: SKIP")))
		var instructions: String = str(prepared.get("instructions", ""))
		if not instructions.is_empty():
			print(instructions)
		if quit_when_done and is_inside_tree():
			get_tree().quit(0)
		return prepared
	frame4230_capture_active = true
	frame4230_capture_options = options.duplicate()
	frame4230_capture_options["quit"] = quit_when_done
	_frame4230_warmup_left = int(options.get("warmup", FRAME4230_DEFAULT_WARMUP))
	print("frame4230 capture: warming up %d frame(s) at %s" % [
		_frame4230_warmup_left,
		str(options.get("output", FRAME4230_DEFAULT_OUTPUT))])
	return prepared


## Places the camera and configures the window/HUD/player for the capture.
## Headless-safe: without a display server it returns a labelled skip (and
## writes nothing). Never renders by itself.
func prepare_frame4230_capture(options: Dictionary) -> Dictionary:
	var report: Dictionary = {
		"disposition": "skipped",
		"reason": "",
		"label": "",
		"instructions": "",
		"camera": Dictionary(),
		"mission": Dictionary(),
	}
	if DisplayServer.get_name() == "headless":
		report["reason"] = "headless"
		report["label"] = "frame4230 capture: SKIP (headless display server cannot present a frame)"
		report["instructions"] = _frame4230_instructions()
		return report
	if camera == null:
		report["reason"] = "no Camera3D node"
		report["label"] = "frame4230 capture: SKIP (no Camera3D node)"
		report["instructions"] = _frame4230_instructions()
		return report
	# Window: the oracle size by default. CONTENT_SCALE_MODE_DISABLED keeps the
	# 3D viewport at exactly WxH (the project stretch mode is canvas_items).
	if is_inside_tree() and get_window() != null:
		var size: Vector2i = options.get("size", FRAME4230_DEFAULT_SIZE)
		get_window().content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
		get_window().size = size
	var mission: String = str(options.get("mission", ""))
	if not mission.is_empty():
		# The capture can start from the boot flow (no front-end menu pass):
		# leave it for the front-end state first, as the menu path does.
		_frontend_prepare_flow()
		report["mission"] = begin_mission(mission)
		# Capture mode freezes step_once, so the loading overlay's tick-driven
		# fade never runs and the still frame would show the overlay, not the
		# world. Complete the fade deterministically before the warm-up.
		if loading_layer != null and is_instance_valid(loading_layer) and loading_layer.loading:
			loading_layer.advance(JCLoadingLayer.FADE_TICKS)
	if bool(options.get("hide_hud", true)) and hud_layer != null:
		hud_layer.visible = false
	# The boot front end is open over the world; the capture composes the game
	# frame, so close it (the minimap capture path does the same).
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.close()
	if bool(options.get("hide_player", true)):
		if player_character != null:
			player_character.visible = false
		if canopy_instance != null:
			canopy_instance.visible = false
	var applied := apply_frame4230_camera()
	report["camera"] = applied
	if applied.get("disposition", "") != "ok":
		report["reason"] = str(applied.get("error", "camera unavailable"))
		report["label"] = "frame4230 capture: SKIP (%s)" % report["reason"]
		report["instructions"] = _frame4230_instructions()
		return report
	# W14.12: the capture owns the camera, so the water clipmap must recentre
	# to the oracle eye explicitly (the _process recentre path is skipped in
	# capture mode).
	_update_water_clipmap(true)
	# C4: without a mission the streaming stack is not attached, but the
	# chunk textures/material the terrain needs come from it. Start it under
	# World3D for the capture and let the capture camera drive its cell.
	if mission.is_empty() and streaming_bridge == null and game_bridge != null \
			and game_bridge.has_method("start_streaming"):
		var started: Dictionary = game_bridge.start_streaming(world_3d)
		streaming_report = started
		if started.get("disposition", "") == "ok":
			streaming_bridge = started.get("bridge")
	# The capture freezes the simulation, so the streamer never advances and
	# generates no attach events. Inject the chunks around the camera through
	# the documented observer seam and drain them: this materializes the
	# decoded per-chunk terrain materials the patch split needs.
	if streaming_bridge != null and camera != null:
		var eye_chunk := Vector2i(
			floori((camera.global_position.x + 16384.0) / 512.0),
			floori((camera.global_position.z + 16384.0) / 512.0))
		for dx in range(-4, 5):
			for dz in range(-4, 5):
				var col := eye_chunk.x + dx
				var row := eye_chunk.y + dz
				if col < 0 or col > 63 or row < 0 or row > 63:
					continue
				streaming_bridge.push_observer_event(
					col * 8 - 256 + 4, row * 8 - 256 + 4, true, true, 0)
		while true:
			var drained: Dictionary = streaming_bridge.drain_pending()
			if int(drained.get("pending", 0)) == 0:
				break
		_apply_streamed_terrain_material()
	# C5 minimap capture: apply one minimap frame around the decoded frame-4230
	# eye so the crop is comparable with the oracle's minimap (no mission
	# needed; the bridge plan + world-data bake are content-driven).
	if bool(options.get("minimap", false)):
		report["minimap"] = apply_capture_minimap(
			Vector2i(options.get("size", FRAME4230_DEFAULT_SIZE)),
			bool(options.get("minimap_bake", false)))
	# C2: the capture enables the projected shadow mask (A/B) so the frame
	# carries the real casters of the followed 64 m cell. Presentation only:
	# the simulation hash is captured in the report and never moves.
	set_shadow_enabled(true)
	report["shadow"] = shadow_caster_report
	report["disposition"] = "ready"
	report["label"] = "frame4230 capture: ready"
	return report


## Sets the live Camera3D to the decoded frame-4230 view. The parameters come
## from the native seam (JCWorldAssembler.frame_camera_params), so the capture
## and the assembled "Frame4230Camera" node share one composition. Returns
## {disposition, error, params, transform}; never throws.
func apply_frame4230_camera() -> Dictionary:
	var report: Dictionary = {
		"disposition": "skipped",
		"error": "",
		"params": Dictionary(),
		"transform": Transform3D(),
	}
	if camera == null:
		report["error"] = "no Camera3D node"
		return report
	if not ClassDB.class_exists("JCWorldAssembler"):
		report["error"] = "JCWorldAssembler not registered"
		return report
	var assembler: Object = ClassDB.instantiate("JCWorldAssembler")
	if assembler == null:
		report["error"] = "JCWorldAssembler instantiation failed"
		return report
	var params: Dictionary = assembler.frame_camera_params()
	var transform: Transform3D = params.get("transform", Transform3D())
	if not transform.origin.is_finite():
		report["error"] = "frame camera transform is not finite"
		return report
	camera.global_transform = transform
	camera.fov = float(params.get("fov_degrees", 65.0))
	camera.current = true
	report["disposition"] = "ok"
	report["params"] = params
	report["transform"] = camera.global_transform
	return report


## C5 minimap capture: composes one minimap frame centred on the frame-4230
## camera (decoded eye + heading) and applies it to the HUD. The bridge builds
## the decoded minimap plan and the world-data bake from content; a mission is
## not needed (the bake reads the installation, not session state). Returns a
## report with the frame, the bake summary and a labelled disposition.
func apply_capture_minimap(size: Vector2i = FRAME4230_DEFAULT_SIZE,
		show_bake: bool = false) -> Dictionary:
	var report: Dictionary = {
		"disposition": "skipped",
		"reason": "",
		"frame": Dictionary(),
		"bake": Dictionary(),
	}
	if camera == null:
		report["reason"] = "no Camera3D node"
		return report
	if game_bridge == null or not game_bridge.has_method("minimap_state"):
		report["reason"] = "bridge minimap_state unavailable"
		return report
	var hud := _ensure_hud()
	if hud == null:
		report["reason"] = "no HudLayer"
		return report
	hud.apply_layout(size)
	hud.set_hud_visible(true)
	# The standalone background/raster elements overlap the minimap content
	# (same decoded rect); keep only the composed minimap subtree for the crop.
	for duplicate in ["minimap_background", "minimap_raster"]:
		if hud.elements.has(duplicate):
			(hud.elements[duplicate] as Control).visible = false
	if hud_layer != null:
		hud_layer.visible = true
	# The boot front end is open over the HUD; close it for the capture.
	if frontend_menu != null and is_instance_valid(frontend_menu):
		frontend_menu.close()
	var eye := camera.global_position
	var forward := -camera.global_basis.z
	var snapshot: Dictionary = {
		"viewport": [size.x, size.y],
		"player": {
			"position": [eye.x, eye.y, eye.z],
			"velocity": [forward.x * 25.0, 0.0, forward.z * 25.0],
		},
		"heading": atan2(forward.x, forward.z),
		"hspeed": 25.0,
		"dt": FIXED_DT,
		"zoom_z": minimap_zoom_z,
		"markers": [],
		"bake": true,
		"bake_pixels": show_bake,
		"tiles_x": 2,
		"tiles_y": 2,
	}
	var state: Dictionary = game_bridge.minimap_state(snapshot)
	var frame: Dictionary = state.get("frame", {})
	if frame.is_empty():
		report["reason"] = "bridge returned no minimap frame"
		return report
	update_minimap(frame)
	report["disposition"] = "ok"
	report["frame"] = frame
	report["bake"] = state.get("bake", {})
	var bake: Dictionary = report["bake"]
	var raster_info: Dictionary = state.get("raster", {})
	var baked_rgba: PackedByteArray = bake.get("rgba", PackedByteArray())
	var bake_width := int(bake.get("width", 512))
	var bake_height := int(bake.get("height", 512))
	if show_bake and bake_width > 0 and bake_height > 0 \
			and baked_rgba.size() == bake_width * bake_height * 4:
		var image := Image.create_from_data(
			bake_width, bake_height, false, Image.FORMAT_RGBA8, baked_rgba)
		var texture := ImageTexture.create_from_image(image)
		var bake_rect := hud._minimap_bake as TextureRect
		if bake_rect != null:
			# The bake window is the camera tile window at 8 m/texel; the
			# report carries its world frame.
			var origin_x := float(bake.get("origin_x", raster_info.get("origin_x", -16384.0)))
			var origin_z := float(bake.get("origin_z", raster_info.get("origin_z", -16384.0)))
			var span_x := float(bake.get("span_x", raster_info.get("span", 32768.0)))
			var span_z := float(bake.get("span_z", raster_info.get("span", 32768.0)))
			var texels_x := float(bake.get("width", raster_info.get("texels", 512)))
			var texels_z := float(bake.get("height", raster_info.get("texels", 512)))
			var u := (eye.x - origin_x) / span_x * texels_x
			var v := (eye.z - origin_z) / span_z * texels_z
			var half_u := maxf(float(frame.get("radius_m", 0.0)) / (span_x / texels_x), 1.0)
			var half_v := maxf(float(frame.get("radius_m", 0.0)) / (span_z / texels_z), 1.0)
			var atlas := AtlasTexture.new()
			atlas.atlas = texture
			atlas.region = Rect2(u - half_u, v - half_v, half_u * 2.0, half_v * 2.0)
			bake_rect.texture = atlas
			report["region"] = {
				"u": u, "v": v, "half_u": half_u, "half_v": half_v,
				"cell_m": span_x / texels_x,
			}
			print("minimap capture: bake region u %.1f v %.1f half %.2f/%.2f texels (%.1f m/texel)" % [
				u, v, half_u, half_v, span_x / texels_x])
	print("minimap capture: rect %s zoom %.4f radius %.1f m rotation %.4f" % [
		str(frame.get("minimap", {})), float(frame.get("zoom_z", 0.0)),
		float(frame.get("radius_m", 0.0)), float(frame.get("rotation_rad", 0.0))])
	print("minimap capture: bake hash %s layers %d window %s heightfield %s roads %s water %s" % [
		str(bake.get("hash", "")), (bake.get("layers", []) as Array).size(),
		str(bake.get("window", {})), str(bake.get("heightfield", "")),
		str(bake.get("roads", "")), str(bake.get("water", ""))])
	return report


## One rendered frame of capture: counts the deterministic warm-up down, then
## saves the PNG and quits (0 on success, 1 on a capture error).
func _frame4230_capture_tick() -> void:
	if _frame4230_warmup_left > 0:
		_frame4230_warmup_left -= 1
		return
	var result := finish_frame4230_capture()
	frame4230_capture_active = false
	if bool(frame4230_capture_options.get("quit", true)) and is_inside_tree():
		get_tree().quit(0 if result.get("disposition", "") == "ok" else 1)


## Saves the current viewport as a PNG and prints the gate command. Called by
## the capture tick after the warm-up; also callable directly once a frame has
## been presented. Headless returns an error (no presented frame).
func finish_frame4230_capture() -> Dictionary:
	var report: Dictionary = {
		"disposition": "error",
		"error": "",
		"path": "",
		"gate_command": "",
	}
	if DisplayServer.get_name() == "headless":
		report["error"] = "headless display server has no presented frame"
		return report
	if not is_inside_tree() or get_viewport() == null:
		report["error"] = "not inside the scene tree"
		return report
	var texture := get_viewport().get_texture()
	if texture == null:
		report["error"] = "no viewport texture"
		return report
	var image: Image = texture.get_image()
	if image == null or image.get_width() == 0 or image.get_height() == 0:
		report["error"] = "viewport image is empty"
		return report
	var configured: String = str(frame4230_capture_options.get("output", FRAME4230_DEFAULT_OUTPUT))
	var path: String = configured
	if configured.begins_with("res://") or configured.begins_with("user://"):
		path = ProjectSettings.globalize_path(configured).simplify_path()
	var directory := path.get_base_dir()
	if not directory.is_empty():
		DirAccess.make_dir_recursive_absolute(directory)
	var error: Error = image.save_png(path)
	if error != OK:
		report["error"] = error_string(error)
		return report
	report["disposition"] = "ok"
	report["path"] = path
	report["gate_command"] = _frame4230_gate_command(path)
	print("frame4230 capture: %s (%dx%d)" % [path, image.get_width(), image.get_height()])
	# The capture-only streaming stack (started under World3D when no mission
	# owns one) must be torn down before the tree frees its parent nodes.
	_stop_streaming()
	if camera != null:
		print("frame4230 camera: eye %s forward %s fov %s" % [
			str(camera.global_position), str(-camera.global_basis.z), str(camera.fov)])
	if shadow_enabled and not str(frame4230_capture_options.get("mask_output", "")).is_empty():
		report["mask"] = _save_shadow_mask_capture(
			str(frame4230_capture_options.get("mask_output", "")))
	print("frame4230 gate: %s" % report["gate_command"])
	return report


## C4: rebuilds the whole-island patch as one surface per 512 m
## GlobalTerrainData chunk and assigns each surface the chunk's decoded
## jc_terrain_ps11 material, materialized by the streamer at capture start.
## The patch UVs are chunk-relative (terrain_bridge: UV = (world -
## chunk_origin) / 512), so each surface samples its own chunk's t0 base and
## t3 weight tiles with the shared t1 detail texture. Chunks without a
## materialized chunk node keep the eye chunk's material. No-op when no chunk
## material exists (no content). The streamed chunk quads themselves stay the
## flat W2.2 skeleton and are never touched.
func _apply_streamed_terrain_material() -> void:
	if terrain_mesh_instance == null or terrain_mesh_instance.mesh == null:
		return
	var materials: Dictionary = {}
	var parents: Array[Node] = []
	if mission_world_root != null:
		parents.append(mission_world_root)
	if world_3d != null:
		parents.append(world_3d)
	for parent in parents:
		for node in parent.find_children("TerrainChunk_*", "MeshInstance3D", true, false):
			var chunk := node as MeshInstance3D
			if chunk.mesh == null or chunk.mesh.get_surface_count() == 0:
				continue
			var material: Material = chunk.mesh.surface_get_material(0)
			if material == null:
				continue
			materials[Vector2i(int(chunk.get_meta("chunk_col", 0)),
					int(chunk.get_meta("chunk_row", 0)))] = material
	if materials.is_empty():
		return
	var eye: Vector3 = camera.global_position if camera != null else Vector3.ZERO
	var eye_chunk := Vector2i(floori((eye.x + 16384.0) / 512.0),
			floori((eye.z + 16384.0) / 512.0))
	var fallback: Material = materials.get(eye_chunk, materials.values()[0])
	var arrays: Array = terrain_mesh_instance.mesh.surface_get_arrays(0)
	var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
	var normals: PackedVector3Array = arrays[Mesh.ARRAY_NORMAL]
	var uvs: PackedVector2Array = arrays[Mesh.ARRAY_TEX_UV]
	var indices: PackedInt32Array = arrays[Mesh.ARRAY_INDEX]
	# One triangle list per chunk (the 512 m grid anchored at -16384 m, the
	# same mapping as jc_stream_cell_to_terrain_chunk).
	var groups: Dictionary = {}
	for triangle in range(0, indices.size(), 3):
		var a := indices[triangle]
		var b := indices[triangle + 1]
		var c := indices[triangle + 2]
		var x := (vertices[a].x + vertices[b].x + vertices[c].x) / 3.0
		var z := (vertices[a].z + vertices[b].z + vertices[c].z) / 3.0
		var key := Vector2i(floori((x + 16384.0) / 512.0), floori((z + 16384.0) / 512.0))
		# Only materialized chunks get their own surface; everything else goes
		# into one fallback surface (Godot caps surfaces per mesh).
		if not materials.has(key):
			key = Vector2i(-1, -1)
		if not groups.has(key):
			groups[key] = PackedInt32Array()
		var group: PackedInt32Array = groups[key]
		group.push_back(a)
		group.push_back(b)
		group.push_back(c)
		groups[key] = group
	# One surface per chunk: only the chunk's vertices, remapped to local
	# indices, so the mesh stays compact and each surface is independent.
	var split := ArrayMesh.new()
	for key in groups:
		var group: PackedInt32Array = groups[key]
		var chunk_origin := Vector2(float(key.x) * 512.0 - 16384.0,
				float(key.y) * 512.0 - 16384.0)
		var remap: Dictionary = {}
		var out_vertices := PackedVector3Array()
		var out_normals := PackedVector3Array()
		var out_uvs := PackedVector2Array()
		var out_indices := PackedInt32Array()
		for index in group:
			if not remap.has(index):
				remap[index] = out_vertices.size()
				out_vertices.push_back(vertices[index])
				if index < normals.size():
					out_normals.push_back(normals[index])
				if key != Vector2i(-1, -1):
					# The documented terrain mapper UV: chunk-relative
					# ((world - chunk_origin) / 512), recomputed per surface so
					# a boundary vertex duplicated into the neighbour samples
					# its own chunk instead of inheriting the shared UV.
					out_uvs.push_back(Vector2(
						(vertices[index].x - chunk_origin.x) / 512.0,
						(vertices[index].z - chunk_origin.y) / 512.0))
				elif index < uvs.size():
					out_uvs.push_back(uvs[index])
			out_indices.push_back(int(remap[index]))
		var surface: Array = []
		surface.resize(Mesh.ARRAY_MAX)
		surface[Mesh.ARRAY_VERTEX] = out_vertices
		surface[Mesh.ARRAY_NORMAL] = out_normals
		surface[Mesh.ARRAY_TEX_UV] = out_uvs
		surface[Mesh.ARRAY_INDEX] = out_indices
		split.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, surface)
		split.surface_set_material(split.get_surface_count() - 1,
				materials.get(key, fallback))
	terrain_mesh_instance.mesh = split
	print("frame4230 terrain material: %d chunk surfaces (%d materials)" % [
		split.get_surface_count(), materials.size()])


## C2 evidence capture: saves the projected shadow-mask target (the 1024^2
## SubViewport the capture already renders with the mask enabled) and prints
## its contract statistics: the decoded white clear, the non-white caster
## coverage (count, fraction, bbox), the RGBA FNV-1a hash (the shader probe
## convention: evidence for one host, never a pinned golden) and the receiver
## UV rows that the gate's exact matrix pins. Returns
## {disposition, path, width, height, white_pixels, white_fraction,
## black_pixels, other_pixels, non_white_pixels, bbox, rgba_fnv_hash,
## receiver_rows, cell, simulation_hash_before/after}. Never fabricates: a
## missing mask pass or an empty image is a labelled skip.
func _save_shadow_mask_capture(configured: String) -> Dictionary:
	var report: Dictionary = {
		"disposition": "skipped",
		"reason": "",
		"path": "",
	}
	if shadow_viewport == null or not is_instance_valid(shadow_viewport):
		report["reason"] = "no shadow mask pass"
		return report
	var texture: Texture2D = shadow_viewport.get_texture()
	if texture == null:
		report["reason"] = "no mask texture"
		return report
	var image: Image = texture.get_image()
	if image == null or image.get_width() == 0 or image.get_height() == 0:
		report["reason"] = "mask image is empty"
		return report
	if image.get_format() != Image.FORMAT_RGBA8:
		image.convert(Image.FORMAT_RGBA8)
	var path: String = configured
	if configured.begins_with("res://") or configured.begins_with("user://"):
		path = ProjectSettings.globalize_path(configured).simplify_path()
	var directory := path.get_base_dir()
	if not directory.is_empty():
		DirAccess.make_dir_recursive_absolute(directory)
	var error: Error = image.save_png(path)
	if error != OK:
		report["reason"] = error_string(error)
		return report
	var width := image.get_width()
	var height := image.get_height()
	var data: PackedByteArray = image.get_data()
	var white := 0
	var black := 0
	var other := 0
	var min_x := width
	var min_y := height
	var max_x := -1
	var max_y := -1
	for y: int in range(height):
		for x: int in range(width):
			var offset: int = (y * width + x) * 4
			var red: int = data[offset]
			var green: int = data[offset + 1]
			var blue: int = data[offset + 2]
			if red == 255 and green == 255 and blue == 255:
				white += 1
			else:
				if red == 0 and green == 0 and blue == 0:
					black += 1
				else:
					other += 1
				min_x = mini(min_x, x)
				min_y = mini(min_y, y)
				max_x = maxi(max_x, x)
				max_y = maxi(max_y, y)
	var hash_value: int = JCShaderPixelProbe.hash_bytes(data)
	var receiver: Dictionary = shadow_report.get("receiver", {})
	report["disposition"] = "ok"
	report["path"] = path
	report["width"] = width
	report["height"] = height
	report["white_pixels"] = white
	report["white_fraction"] = float(white) / float(width * height)
	report["black_pixels"] = black
	report["other_pixels"] = other
	report["non_white_pixels"] = black + other
	report["bbox"] = [min_x, min_y, max_x, max_y] if max_x >= 0 else []
	report["rgba_fnv_hash"] = hash_value
	report["rgba_fnv_hash_hex"] = JCShaderPixelProbe.format_hash(hash_value)
	report["receiver_rows"] = receiver.get("rows", [])
	report["receiver_row_lengths"] = receiver.get("row_lengths", [])
	report["cell"] = shadow_caster_report.get("cell", [])
	report["simulation_hash_before"] = int(
		shadow_caster_report.get("simulation_hash_before", -1))
	report["simulation_hash_after"] = int(
		shadow_caster_report.get("simulation_hash_after", -1))
	print("frame4230 shadow mask: %s (%dx%d, white %d = %.6f, non-white %d [black %d, other %d], bbox %s, rgba-fnv %s)" % [
		path, width, height, white, float(white) / float(width * height),
		black + other, black, other, str(report["bbox"]),
		str(report["rgba_fnv_hash_hex"])])
	print("frame4230 shadow mask receiver rows: %s (lengths %s)" % [
		str(report["receiver_rows"]), str(report["receiver_row_lengths"])])
	print("frame4230 shadow mask casters: total %d counts %s considered %d culled %d plan %d centre %s" % [
		int(shadow_caster_report.get("total", 0)),
		str(shadow_caster_report.get("counts", {})),
		int(shadow_caster_report.get("considered", 0)),
		int(shadow_caster_report.get("culled", 0)),
		int(shadow_caster_report.get("plan_hash", 0)),
		str(shadow_caster_report.get("cell_centre", []))])
	print("frame4230 shadow mask cell: %s simulation hash %d -> %d (%s)" % [
		str(report["cell"]), int(report["simulation_hash_before"]),
		int(report["simulation_hash_after"]),
		"unchanged" if int(report["simulation_hash_before"]) == int(report["simulation_hash_after"]) else "MOVED"])
	return report


## The headless half of the loop. The reference is external (never committed):
## $JC_FRAME4230_REFERENCE, else the documented dev-tree oracle path.
func _frame4230_gate_command(path: String) -> String:
	var reference: String = OS.get_environment("JC_FRAME4230_REFERENCE")
	if reference.is_empty():
		reference = "<dev-tree>/out/render-origin/oracle-sw-4230.ppm"
	return "python3 tools/frame4230_gate.py --rendered %s --reference %s" % [path, reference]


## Frontend instructions printed by the headless skip (the gate needs a real
## GPU-presented frame, so CI cannot close it).
func _frame4230_instructions() -> String:
	return ("frame 4230 needs a GPU-presented frame; run without --headless on a desktop:\n"
		+ "  godot --path godot -- --frame4230=build/frame4230_capture.png"
		+ " --frame4230-mission=A1M1\n"
		+ "(drop --frame4230-mission=A1M1 to capture whatever scene is loaded)\n"
		+ "then run the gate:\n"
		+ "  " + _frame4230_gate_command("build/frame4230_capture.png"))


## --- C6 shader pixel probe ------------------------------------------------


## Parses the shader-pixel flags out of a user-arg list (the args after `--`).
## `--shader-pixels[=DIR]` (or `--shader-pixels DIR`) enables the probe;
## unknown args are ignored, like the frame-4230 parser. Pure: no engine
## state, identical input -> identical Dictionary.
static func parse_shader_pixels_args(args: PackedStringArray) -> Dictionary:
	var options: Dictionary = {
		"enabled": false,
		"output_dir": SHADER_PIXELS_DEFAULT_OUTPUT_DIR,
	}
	var index: int = 0
	while index < args.size():
		var arg: String = args[index]
		if arg == SHADER_PIXELS_FLAG:
			options["enabled"] = true
			if index + 1 < args.size() and not args[index + 1].begins_with("--"):
				options["output_dir"] = args[index + 1]
				index += 1
		elif arg.begins_with(SHADER_PIXELS_FLAG + "="):
			options["enabled"] = true
			var value: String = arg.substr(SHADER_PIXELS_FLAG.length() + 1)
			if not value.is_empty():
				options["output_dir"] = value
		index += 1
	return options


## Starts the probe from _ready when the flag is present (frame-4230 wins if
## both are passed: one capture owns the frame at a time).
func _maybe_start_shader_pixels() -> void:
	if frame4230_capture_active:
		return
	var options := parse_shader_pixels_args(OS.get_cmdline_user_args())
	if not bool(options.get("enabled", false)):
		return
	start_shader_pixels_capture(options, true)


## Starts the offscreen 17-shader capture and returns the preparation report.
## Headless-safe: without a rendering driver it prints a labelled skip with
## the user-run command and writes nothing. quit_when_done is false in tests.
func start_shader_pixels_capture(options: Dictionary, quit_when_done: bool = true) -> Dictionary:
	var report: Dictionary = {
		"disposition": "skipped",
		"reason": "",
		"label": "",
		"instructions": "",
		"rendered": 0,
		"manifest": "",
	}
	if not JCShaderPixelProbe.rendering_available():
		var count: int = JCShaderPixelProbe.shaders().size()
		report["reason"] = JCShaderPixelProbe.skip_reason()
		report["label"] = "shader pixels: SKIP (%s): %d/%d shaders parse; 0 rendered, %d would render" % [
			report["reason"], count, count, count]
		report["instructions"] = _shader_pixels_instructions()
		print(String(report["label"]))
		print(String(report["instructions"]))
		if quit_when_done and is_inside_tree():
			get_tree().quit(0)
		return report
	var scene: Dictionary = JCShaderPixelProbe.build_probe_scene(self)
	_shader_pixels_viewport = scene["viewport"]
	_shader_pixels_quad = scene["quad"]
	_shader_pixels_textures = JCShaderPixelProbe.make_probe_textures()
	_shader_pixels_index = 0
	_shader_pixels_configured = false
	_shader_pixels_entries = []
	shader_pixels_capture_active = true
	shader_pixels_capture_options = options.duplicate()
	shader_pixels_capture_options["quit"] = quit_when_done
	print("shader pixels: rendering %d shaders at %dx%d into %s" % [
		JCShaderPixelProbe.shaders().size(),
		JCShaderPixelProbe.PROBE_SIZE.x, JCShaderPixelProbe.PROBE_SIZE.y,
		str(options.get("output_dir", SHADER_PIXELS_DEFAULT_OUTPUT_DIR))])
	report["disposition"] = "ready"
	report["label"] = "shader pixels: ready"
	return report


## One rendered frame per shader: configure the material, wait a frame, then
## read the viewport image and record it. Never reads before a frame with the
## material was drawn (no stale or fabricated hash).
func _shader_pixels_capture_tick() -> void:
	var paths: Array[String] = JCShaderPixelProbe.shaders()
	if (_shader_pixels_viewport == null or _shader_pixels_quad == null
			or _shader_pixels_index >= paths.size()):
		_finish_shader_pixels_capture()
		return
	var path: String = paths[_shader_pixels_index]
	if not _shader_pixels_configured:
		var shader := load(path) as Shader
		if shader == null:
			_shader_pixels_entries.append({
				"shader": path.get_file(), "png": "", "path": "", "hash": 0,
				"hash_hex": "", "sanity": {"ok": false, "failures": ["shader failed to load"]},
				"ok": false, "error": "shader failed to load",
			})
			_shader_pixels_index += 1
			return
		_shader_pixels_quad.material_override = JCShaderPixelProbe.build_material(
			shader, path, _shader_pixels_textures)
		_shader_pixels_configured = true
		return
	var image: Image = _shader_pixels_viewport.get_texture().get_image()
	var output_dir: String = JCShaderPixelProbe.output_dir_absolute(
		str(shader_pixels_capture_options.get("output_dir", SHADER_PIXELS_DEFAULT_OUTPUT_DIR)))
	var entry: Dictionary = JCShaderPixelProbe.capture_entry(path, image, output_dir)
	_shader_pixels_entries.append(entry)
	var sanity: Dictionary = entry.get("sanity", {})
	var state: String = "ok" if bool(entry.get("ok", false)) else str(sanity.get("failures", []))
	print("shader pixels: %s %s %s" % [entry.get("png", ""), entry.get("hash_hex", ""), state])
	_shader_pixels_index += 1
	_shader_pixels_configured = false


## Writes the hash manifest, prints the summary and quits (0 only when all 17
## rendered and every sanity check passed).
func _finish_shader_pixels_capture() -> void:
	var paths: Array[String] = JCShaderPixelProbe.shaders()
	var output_dir: String = JCShaderPixelProbe.output_dir_absolute(
		str(shader_pixels_capture_options.get("output_dir", SHADER_PIXELS_DEFAULT_OUTPUT_DIR)))
	var manifest: String = JCShaderPixelProbe.write_manifest(output_dir, _shader_pixels_entries)
	var rendered: int = 0
	var failed: int = 0
	for entry: Dictionary in _shader_pixels_entries:
		if not String(entry.get("hash_hex", "")).is_empty():
			rendered += 1
		if not bool(entry.get("ok", false)):
			failed += 1
	print("shader pixels: %d/%d rendered, %d sanity failure(s)" % [rendered, paths.size(), failed])
	if not manifest.is_empty():
		print("shader pixels manifest: %s" % manifest)
	shader_pixels_capture_active = false
	if _shader_pixels_viewport != null:
		_shader_pixels_viewport.free()
		_shader_pixels_viewport = null
	_shader_pixels_quad = null
	if bool(shader_pixels_capture_options.get("quit", true)) and is_inside_tree():
		get_tree().quit(1 if failed > 0 or rendered < paths.size() else 0)


## Frontend instructions printed by the headless skip (the probe needs a real
## rendering driver, so CI cannot close C6).
func _shader_pixels_instructions() -> String:
	return ("shader pixels need a GPU-presented frame; run without --headless on a desktop:\n"
		+ "  godot --path godot -- --shader-pixels\n"
		+ "PNGs and the 64-bit hashes go to build/shader_pixels/ (ignored);\n"
		+ "the same harness runs in the test suite: godot/tests/shader_pixels.gd")


## --- W13.4 diagnostics dump ------------------------------------------------

## Parses the `--` user args for the diagnostics dump: {enabled, output,
## interval}. `--diagnostics[=PATH]` (or `--diagnostics PATH`) enables it;
## `--diagnostics-interval=N` sets the fixed-tick cadence (negative -> 0,
## malformed -> 0, both meaning "boot and exit only"). Unknown args are
## ignored, like the frame-4230 parser.
static func parse_diagnostics_args(args: PackedStringArray) -> Dictionary:
	var options: Dictionary = {
		"enabled": false,
		"output": DIAGNOSTICS_DEFAULT_OUTPUT,
		"interval": DIAGNOSTICS_DEFAULT_INTERVAL,
	}
	var index: int = 0
	while index < args.size():
		var arg: String = args[index]
		if arg == DIAGNOSTICS_FLAG:
			options["enabled"] = true
			if index + 1 < args.size() and not args[index + 1].begins_with("--"):
				options["output"] = args[index + 1]
				index += 1
		elif arg.begins_with(DIAGNOSTICS_FLAG + "="):
			options["enabled"] = true
			var value: String = arg.substr(DIAGNOSTICS_FLAG.length() + 1)
			if not value.is_empty():
				options["output"] = value
		elif arg.begins_with(DIAGNOSTICS_INTERVAL_FLAG):
			options["interval"] = maxi(
				0, arg.substr(DIAGNOSTICS_INTERVAL_FLAG.length()).to_int())
		index += 1
	return options


## Starts the dump from _ready when the flag is present: stores the parsed
## options and writes the first dump immediately (so even a run that never
## reaches a tick leaves a file). A refused/unwritable path prints a labelled
## SKIP with the structured reason.
func _maybe_start_diagnostics() -> void:
	var options := parse_diagnostics_args(OS.get_cmdline_user_args())
	if not bool(options.get("enabled", false)):
		return
	diagnostics_dump_enabled = true
	diagnostics_dump_path = str(options.get("output", DIAGNOSTICS_DEFAULT_OUTPUT))
	diagnostics_dump_interval = int(options.get("interval", DIAGNOSTICS_DEFAULT_INTERVAL))
	var dumped := dump_diagnostics()
	if str(dumped.get("disposition", "")) != "ok":
		print("diagnostics dump: SKIP (%s)" % str(dumped.get("error", {})))


## The canonical diagnostics text: a fixed header (no absolute paths), then
## the W13.2 `jc_diagnostics` report, its presentation-only companion and the
## archive content census. Without the native extension it is a labelled
## unavailable block, never an empty file or a crash.
func diagnostics_text() -> String:
	var lines := PackedStringArray()
	lines.append("jc_diagnostics_dump")
	lines.append("tick=%d" % tick)
	if game_bridge == null:
		lines.append("disposition=unavailable")
		lines.append("reason=the native extension is not loaded")
		return "\n".join(lines) + "\n"
	var report: Dictionary = game_bridge.diagnostics_report()
	lines.append("disposition=%s" % str(report.get("disposition", "")))
	lines.append("flow=%s" % game_bridge.flow_state())
	lines.append("enabled=%d" % (1 if bool(report.get("enabled", false)) else 0))
	lines.append("simulation_hash=%d" % int(report.get("simulation_hash", 0)))
	lines.append("presentation_only=%d" % (
		1 if bool(report.get("presentation_only", false)) else 0))
	var content: Dictionary = report.get("content", {})
	lines.append("content record_count=%d arc_count=%d cache_key=%s lookups=%d hits=%d misses=%d errors=%d bytes=%d" % [
		int(content.get("record_count", 0)),
		int(content.get("arc_count", 0)),
		str(content.get("cache_key", "")),
		int(content.get("lookups", 0)),
		int(content.get("hits", 0)),
		int(content.get("misses", 0)),
		int(content.get("errors", 0)),
		int(content.get("bytes", 0)),
	])
	for block: String in [str(report.get("report", "")), str(report.get("presentation_report", ""))]:
		var trimmed: String = block.strip_edges()
		if not trimmed.is_empty():
			lines.append(trimmed)
	return "\n".join(lines) + "\n"


## W13.4: writes diagnostics_text() to `path` (default: the configured path;
## "-" prints to stdout). res:// and user:// paths are globalized first. The
## original installation is never written: a path inside asset_manifest's root
## is refused with a structured error. Returns {disposition, path, tick,
## simulation_hash, bytes, error}.
func dump_diagnostics(path: String = "") -> Dictionary:
	var report: Dictionary = {
		"disposition": "error",
		"path": "",
		"tick": tick,
		"simulation_hash": 0,
		"bytes": 0,
		"error": {"reason": "diagnostics dump unavailable"},
	}
	var configured: String = path if not path.is_empty() else diagnostics_dump_path
	var text: String = diagnostics_text()
	report["bytes"] = text.to_utf8_buffer().size()
	if game_bridge != null:
		report["simulation_hash"] = int(
			game_bridge.diagnostics_report().get("simulation_hash", 0))
	if configured == "-":
		print(text)
		report["disposition"] = "ok"
		report["path"] = "-"
		return report
	# Godot resolves relative paths against the project directory (godot/),
	# so globalize them here too: directory creation and the file write must
	# agree, and the default res://../build path lands in the repo build tree.
	var target: String = configured
	if configured.begins_with("res://") or configured.begins_with("user://"):
		target = ProjectSettings.globalize_path(configured).simplify_path()
	elif not configured.is_absolute_path():
		target = ProjectSettings.globalize_path("res://").path_join(configured).simplify_path()
	if asset_manifest != null and asset_manifest.is_inside_installation(target):
		report["error"] = {
			"reason": "refusing to write diagnostics inside the installation: %s" % target,
		}
		if debug_log != null:
			debug_log.error(str(report["error"]["reason"]))
		return report
	var directory: String = target.get_base_dir()
	if not directory.is_empty():
		DirAccess.make_dir_recursive_absolute(directory)
	var file := FileAccess.open(target, FileAccess.WRITE)
	if file == null:
		report["error"] = {
			"reason": "cannot open %s: %s" % [target, error_string(FileAccess.get_open_error())],
		}
		return report
	file.store_string(text)
	file.close()
	diagnostics_dump_count += 1
	report["disposition"] = "ok"
	report["path"] = target
	return report
