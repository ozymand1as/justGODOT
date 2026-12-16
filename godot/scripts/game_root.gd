extends Node

const JCAssetManifest = preload("res://scripts/asset_manifest.gd")
const JCDebugLog = preload("res://scripts/debug_log.gd")

## Composition root for the justGODOT runtime (implementation plan 3.3).
##
## Contract:
##   Inputs: an optional installation root. Resolution order is the initialize()
##   argument, the installation_root export, then JC_GAME_ROOT.
##   Outputs: owns asset_manifest and debug_log, exposes the deterministic
##   integer tick and step_once(). _physics_process() drives step_once().
##   Errors: a missing or invalid installation is logged as a warning and the
##   skeleton keeps running. Tests and CI never need original game files.
##   Provenance: services are created here and injected by reference. Nothing is
##   looked up through the scene tree, groups or autoload globals.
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

## Integer simulation tick. It only advances in step_once(), never in _process.
var tick: int = 0
## Last delta handed to step_once(). Diagnostics only; it never scales the tick.
var last_step_dt: float = 0.0
var initialized: bool = false


func _ready() -> void:
	initialize()


func _physics_process(delta: float) -> void:
	step_once(delta)


## Builds the M0 services. Safe to call again; it resets the tick to zero.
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

	tick = 0
	last_step_dt = 0.0
	initialized = true


## One fixed simulation step. Order per implementation plan 6.1, narrowed to the
## systems that exist in M0:
##   1. consume one input frame            (not implemented yet)
##   2. mission token/command boundary      (not implemented yet)
##   3. player and agent controllers        (not implemented yet)
##   4. AI decisions and spawn commands     (not implemented yet)
##   5. vehicle controllers and routes      (not implemented yet)
##   6. projectiles and effects             (not implemented yet)
##   7. physics step in stable ordinal order(not implemented yet)
##   8. body outcomes, deaths and tokens    (not implemented yet)
##   9. animation cursors                   (not implemented yet)
##  10. checkpoint request service          (not implemented yet)
##  11. canonical diagnostics/hash sampling (tick sample below)
##  12. visual interpolation state          (not implemented yet)
##
## The tick is an integer and dt is not accumulated, so identical call counts
## produce identical state on every host.
func step_once(dt: float) -> void:
	if not initialized:
		initialize()
	tick += 1
	last_step_dt = dt


## Canonical diagnostics sample. M0 mixes only the tick; later systems append
## their own stable fields in step order.
func state_hash() -> int:
	return tick


func shutdown() -> void:
	tick = 0
	last_step_dt = 0.0
	initialized = false
	asset_manifest = null
	debug_log = null


func _check_physics_rate() -> void:
	var configured: int = int(ProjectSettings.get_setting("physics/common/physics_ticks_per_second", 0))
	if configured != FIXED_TICKS_PER_SECOND:
		debug_log.error(
			"physics/common/physics_ticks_per_second is %d, expected %d" % [configured, FIXED_TICKS_PER_SECOND]
		)
