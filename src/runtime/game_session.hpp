#pragma once

#include "core/jc_error.hpp"
#include "mission/mission_csv.hpp"
#include "mission/mission_flow.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"
#include "mission/mission_tokens.hpp"
#include "mission/sequencer.hpp"
#include "mission/world_command_consumer.hpp"
#include "physics/buoyancy_integration.hpp"
#include "physics/jc_physics_world.hpp"
#include "physics/route_follow.hpp"
#include "physics/route_planner.hpp"
#include "runtime/agent_ai.hpp"
#include "runtime/anim_state.hpp"
#include "runtime/audio_director.hpp"
#include "runtime/checkpoint_service.hpp"
#include "runtime/chunk_streamer.hpp"
#include "runtime/combat.hpp"
#include "runtime/diagnostics.hpp"
#include "runtime/entity_registry.hpp"
#include "runtime/parachute.hpp"
#include "runtime/player_controller.hpp"
#include "runtime/projectiles.hpp"
#include "runtime/ragdoll_death.hpp"
#include "runtime/save_system.hpp"
#include "runtime/spawn_realizer.hpp"
#include "runtime/spawn_sink.hpp"
#include "runtime/water_fx.hpp"
#include "runtime/water_locomotion.hpp"
#include "runtime/world_command_realizer.hpp"
#include "runtime/world_terrain.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Game session shell — docs/playability-plan.md W0.1 (JCGameSession), W0.6
// (state machine) and W0.7 (diagnostics). The deterministic composition
// root: one session owns the service graph (mission VM, entity registry,
// spawn/command realization, player controller, checkpoint service,
// diagnostics) and runs ONE fixed tick per step() call in the twelve-phase
// order documented on JCSimulationStep (player_controller.hpp).
//
// Provenance (docs/playability-plan.md section 8): NATIVE ORCHESTRATION.
// Every service it composes is itself a native reimplementation over decoded
// data; this seam adds no claim of original-engine parity, and the
// twelve-phase order is the PLAN's order (documented as native in
// player_controller.hpp), not a decoded original tick order. No asset
// content is invented here: unresolvable spawns stay labelled skips inside
// the spawn sink report.
//
// Layering:
//
//  - Lives in src/runtime (jc_game) like the other runtime service seams.
//    It is the first library tying jc_runtime and jc_physics_world together
//    (jc_runtime does NOT link physics): the physics world is ATTACHED by
//    pointer (attach_physics_world) and stepped in phase 7 only when
//    attached; without it phase 7 is a labelled no-op seam. The just_godot
//    dylib does not link jc_game, so no Jolt symbol joins the extension.
//  - Composition decision (documented, W0.1): the session owns the
//    JCPlayerController DIRECTLY instead of reusing JCSimulationStep.
//    JCSimulationStep::step() runs its own fixed twelve-phase pass with
//    phase 2 a no-op and phase 11 computing its own seam-scoped hash; the
//    session must run the mission VM in phase 2 BETWEEN phase 1 (input) and
//    phase 3 (player) and own the canonical whole-session hash, so it owns
//    the loop itself and consumes the same JCInputFrame/JCPlayerState/
//    JCGameStepResult-adjacent types from player_controller.hpp.
//  - The Godot-facing bridge (W0.2/W0.3) wraps this session: boot,
//    start_mission, step_input, snapshot, state_hash, save/load slots and
//    menu actions all reduce to the methods below; rendering reads the
//    phase-12 snapshot and interpolates only (it never mutates simulation).
//
// Lifecycle contract:
//  - create() validates the spawn point and builds the player controller
//    over the session-owned JCCapsuleCollisionWorld.
//  - attach_* calls borrow collaborators; the borrowed objects must outlive
//    the session. Spawn/audio services must be attached BEFORE
//    start_mission (the spawn realizer, the command realizer and the
//    consumer are built there, in that order).
//  - start_mission takes the definition by value (MissionDefinition is
//    move-only), moves it into its home (the spawn realizer when a resolver
//    is attached, otherwise the session's storage), builds the MissionRuntime
//    over that home, drains the present spawns (start_level commands through
//    the consumer/sink/realizer path when a resolver is attached) and moves
//    the flow state FrontEnd -> Loading. loading_complete() (a transition
//    event) then moves Loading -> Playing; only Playing accepts step().
//  - The session is single-threaded and not reentrant: one public call at a
//    time (the same contract every composed seam documents).
//
// Determinism (plan sections 6.1/9.3): identical JCInputFrame sequences
// against identical attached state produce identical tick, snapshot and
// canonical state_hash, bit for bit. No wall clock anywhere (W0.7 phase
// "timings" are per-phase WORK counters fed to JCDiagnostics — tick counts,
// never measured time), no randomness, no hidden globals, no hash-container
// iteration in any hashed path (the session hash uses fixed field order;
// the composed seams hash their own fixed-order state).
//
// Phase map of step() (the plan's twelve phases; seams labelled with owners):
//   1.  Input frame in ............ WIRED: the frame is filtered through the
//       W0.6 allowed-inputs table before anything consumes it.
//   2.  Mission VM boundary ....... WIRED: MissionRuntime::advance(1), then
//       volume trigger sampling at the player position (native policy: once
//       per tick), then — when an audio director is attached — the director
//       clock advance and the mission-input completion tokens
//       (world_command_realizer.hpp) fed back through MissionRuntime::process.
//       Every emitted WorldCommand list drains through the consumer
//       (classification) with the spawn sink (JCSpawnRealizer) and the
//       command realizer wired as sinks. W5.4: the started .seq timeline
//       players advance one fixed tick here (presentation-only; they never
//       feed the VM). Chunk streaming advances here as a
//       labelled native placement (world update; not one of the twelve).
//   3.  Player controller ......... WIRED: JCPlayerController::step with the
//       filtered frame. W4.5: after the on-foot step (never while a flight is
//       in progress), the water locomotion tick (water_locomotion.hpp) samples
//       the terrain under the feet and applies buoyancy/drag + horizontal
//       speed limits when the water state engages; a None tick hands the
//       player back to the plain on-foot controller. W7.2: while mounted in a
//       vehicle seat the capsule controller is SUSPENDED and the player state
//       is pinned to the occupant anchor instead. Agent controllers:
//       NO-OP seam (owner: W6/W5).
//   4.  AI decisions/spawns ....... NO-OP seam (owner: W6/W5). Spawn
//       realization of VM-emitted spawns already ran through the phase-2
//       sinks; autonomous AI spawn decisions are not wired yet.
//   5.  Vehicles .................. W7.2 WIRED (seat enter/exit on the F edge,
//       occupant anchor, seat camera, mounted-gun aim seam); W7.3 WIRED (native
//       RPM/clutch model + Jolt vehicle); W7.5 WIRED (route autopilot input
//       independent of the player's seat, retry tiers + recovery ladder,
//       deterministic trace).
//   6.  Projectiles/effects ....... NO-OP seam (owner: W6.5). The W6.2 shot
//       resolution steps a projectile deterministically at fire time (one
//       bounded path, no persistent projectile entity); the full projectile/
//       explosion simulation is W6.5. Audio/HUD/status/teleport/checkpoint/
//       movie realization of VM commands already ran through the phase-2
//       command realizer sinks.
//   7.  Physics step .............. WIRED when a JCPhysicsWorld is attached
//       (one fixed Jolt tick, stable ordinal order); otherwise a labelled
//       no-op seam (owner: W0.2 attach / W7). The player capsule is NOT yet
//       a Jolt body (MoveKinematic integration is deferred); the attached
//       world steps independently of the capsule controller.
//   8.  Outcomes .................. WIRED (bounded): checkpoint-request
//       effects recorded by the consumer are bridged into
//       JCCheckpointService::submit (session-assigned id, immediate kind —
//       labelled native: the VM does not distinguish immediate/delayed yet).
//       Teleport application is WIRED (W4.3): the teleport requests the
//       command realizer recorded since the last call are applied to the
//       player with spawn semantics (apply_teleport: feet at the recorded
//       position, velocity zeroed, grounded); unresolved requests (no
//       registered point) stay recorded, never dropped. The teleport
//       POSITION producer is still deferred (owner: W5 mission tokens —
//       mission_tokens.hpp: the VM emits no teleport yet; the injection
//       seam inject_world_command exercises the application until it
//       lands). Deaths/health/tokens: W6.3 WIRED at the damage site (the
//       player combat/damage methods apply health and feed death tokens
//       into the mission VM in phase 3; this phase seeds the damageable
//       profile of spawns realized since the last tick).
//   9.  Animation cursors ......... WIRED (W3.3): the session's player
//       JcAnimCursor advances one fixed tick through
//       jc_anim_cursor_advance (anim_state.hpp; dt = the fixed 1/120 s
//       clock), reading the post-step player state + the filtered frame's
//       action bits. W4.5: the cursor's in_water input is the water
//       runtime's state (Wading/Swimming), set only while no flight is in
//       progress. The cursor joins the canonical hash (phase 11) and the
//       phase-12 snapshot; the Godot driver maps it to clip name + seek
//       (game_root.gd — the state->clip table is labelled native until the
//       decoded animation-set evidence lands, decoding-reference 3.4).
//       W7.2 feeds the vehicle-mount producer (in_vehicle: Drive/Enter/Exit).
//       Agent cursors: NO-OP seam (owner: W6).
//  10. Checkpoint service ......... WIRED: JCCheckpointService::service_due
//       at the post-step tick against the session capture record set
//       (set_checkpoint_capture validates eagerly, so servicing cannot fail
//       on an invalid set).
//  11. Diagnostics/hash ........... WIRED: JCDiagnostics counters (mission
//       ticks, physics steps, checkpoint bytes, spawned meshes/instances,
//       played audio voices — W0.7: per-phase WORK counters, no wall clock;
//       the existing counter enum covers the plan's set, so the registry is
//       NOT extended) + the canonical whole-session state hash in fixed
//       field order (below).
//  12. Interpolation snapshot ..... WIRED (read-only): JCGameSnapshot is
//       built from session state; rendering interpolates only, never mutates
//       simulation.
//
// Errors (invalid_argument): stepping outside the Playing flow state, a
// non-finite player state at step() (rejected BEFORE any phase mutates —
// the tick does not advance and nothing mutates), start_mission outside the
// FrontEnd state, process_token/submit/register_audio_mapping without the
// service they need, and every error forwarded from a composed seam.
// ---------------------------------------------------------------------------

// --- W0.6 state machine -------------------------------------------------------

// The session flow states (plan W0.6). Documented transitions:
// Boot -> FrontEnd -> Loading -> Playing -> Complete | Failed -> FrontEnd.
enum class JCGameFlowState : std::uint8_t {
    Boot,     // initial state: created, nothing started.
    FrontEnd, // menu state: a mission can be started.
    Loading,  // mission start accepted: level load / present spawns done.
    Playing,  // the fixed-tick simulation runs (step() accepted).
    Complete, // the mission completed.
    Failed,   // the mission failed.
};

// Returns the stable lowercase name of a flow state ("boot", ...); any
// out-of-range value returns "unknown". Deterministic and allocation-free.
const char *jc_game_flow_state_name(JCGameFlowState state) noexcept;

// The flow transitions (plan W0.6). start_loading is the mission-start
// request (the session issues it from start_mission); loading_complete is
// issued when the level load is done (the session's start_mission is
// synchronous, so the bridge may issue it immediately); to_front_end returns
// from Complete/Failed to the menu.
enum class JCGameEvent : std::uint8_t {
    boot_complete,    // Boot -> FrontEnd.
    start_loading,    // FrontEnd -> Loading.
    loading_complete, // Loading -> Playing.
    mission_complete, // Playing -> Complete.
    mission_failed,   // Playing -> Failed.
    to_front_end,     // Complete | Failed -> FrontEnd.
};

// Returns the stable lowercase name of an event ("boot_complete", ...); any
// out-of-range value returns "unknown". Deterministic and allocation-free.
const char *jc_game_event_name(JCGameEvent event) noexcept;

// Pure transition function (W0.6): the state after `event` in `state`, or a
// rejected result when the state does not accept the event (the documented
// transition table above is exhaustive; every other pair is rejected with
// invalid_argument). No session state is touched — the caller applies the
// result. Deterministic and total.
[[nodiscard]] JCResult<JCGameFlowState> jc_game_flow_transition(JCGameFlowState state,
                                                                JCGameEvent event) noexcept;

// Sub-state bitmask (W0.6: FMV / pause / save-load modal sub-states). Bits
// combine with |; unknown bits are ignored by every consumer below. The
// sub-states do NOT stop the fixed clock (labelled native policy: pause is
// an input gate, not a clock stop — freezing the simulation clock is a later
// decision); they gate which input reaches the simulation.
inline constexpr std::uint8_t kJCGameSubstateNone = 0;
inline constexpr std::uint8_t kJCGameSubstateFmv = 1u << 0;
inline constexpr std::uint8_t kJCGameSubstatePaused = 1u << 1;
inline constexpr std::uint8_t kJCGameSubstateSaveLoadModal = 1u << 2;
inline constexpr std::uint8_t kJCGameSubstateAll =
    kJCGameSubstateFmv | kJCGameSubstatePaused | kJCGameSubstateSaveLoadModal;

// Every known JCInputFrame action bit (player_controller.hpp). Includes the
// W0.4 native additions (aim/enter-exit/use/reload/pause); the bits are
// additive over the original jump/run/crouch/attack set.
inline constexpr std::uint32_t kJCGameAllInputActions =
    kJCInputActionJump | kJCInputActionRun | kJCInputActionCrouch | kJCInputActionAttack |
    kJCInputActionAim | kJCInputActionEnterExit | kJCInputActionUse | kJCInputActionReload |
    kJCInputActionPause;

// W5.3 native teleport-to-flight policy: after a VM teleport is applied in
// phase 8, the session starts a freefall/parachute flight when the destination
// is clearly airborne over the attached terrain (feet more than this many
// meters above the sampled ground). The A1M1 start teleport (929 m over the
// beach) is the motivating decoded record; the clearance itself is a NATIVE
// threshold, not a decoded fact. No terrain attached => never starts a flight
// (the height cannot be judged), so ground teleports stay plain moves.
inline constexpr float kJcTeleportFlightClearanceMeters = 50.0f;

// The allowed-inputs table (W0.6): which JCInputFrame actions are consumed
// in which state. Labelled native policy:
//  - Playing with NO blocking sub-state: every known action bit is allowed
//    and the analog axes pass through unchanged.
//  - Playing WITH any blocking sub-state (fmv / paused / save_load_modal):
//    no action bit and no axis reaches the simulation.
//  - Boot / FrontEnd / Loading / Complete / Failed: no action bit and no
//    axis reaches the simulation (menu states consume their own events via
//    the bridge menu_action path, never via JCInputFrame; the pause bit is
//    irrelevant there and is ignored).
// Unknown sub-state bits are ignored (they block nothing).
//
// Pause policy (W0.4): kJCInputActionPause is a SESSION CONTROL bit, not a
// simulation action. JCGameSession::step consumes it BEFORE the table above:
// while the flow state is Playing, a rising edge of the pause bit (held this
// frame, not held on the previous raw frame) toggles kJCGameSubstatePaused.
// The toggle runs before the filter so a paused session still consumes the
// pause bit — otherwise it could never unpause. Rising-edge only: holding
// the bit for N ticks toggles once (edge detection is a consumer concern,
// player_controller.hpp). The previous raw frame's action bits are session
// state (deterministic; replay-safe), not part of the canonical hash.
[[nodiscard]] std::uint32_t jc_game_allowed_actions(JCGameFlowState state,
                                                    std::uint8_t substates) noexcept;

// Applies the allowed-inputs table to one frame: disallowed action bits are
// cleared and, when no action is allowed, all four analog axes are zeroed.
// Pure and total: the input frame value type is never mutated in place.
[[nodiscard]] JCInputFrame jc_game_filter_frame(JCGameFlowState state, std::uint8_t substates,
                                                const JCInputFrame &frame) noexcept;

// Value equality on two player states (float arrays compare by value; the
// determinism gate feeds identical bit patterns, so == is exact there).
[[nodiscard]] inline bool jc_player_state_equal(const JCPlayerState &lhs,
                                                const JCPlayerState &rhs) noexcept {
    return lhs.position == rhs.position && lhs.velocity == rhs.velocity &&
           lhs.grounded == rhs.grounded && lhs.stepped_up == rhs.stepped_up &&
           lhs.snapped_down == rhs.snapped_down && lhs.blocked == rhs.blocked;
}

// --- the phase-12 snapshot ----------------------------------------------------

// W6 combat read-out (one block on the phase-12 snapshot): the HUD consumes
// health/armour/ammo/weapon/reload/aim; presentation maps the muzzle effect
// and sound id (the decoded ids, resolved natively on the Godot side) and the
// destroyed-actor swap label. Every field mirrors JCGameSession combat state;
// `state_hash` folds the combat state + player damageable canonical hashes.
struct JCCombatSnapshot {
    int weapon_id = -1;
    std::string weapon_name;
    int ammo = 0;     // rounds in the magazine (-1 = unlimited row, 0 = none)
    int magazine = 0; // authored magazine size (0/-1 = no magazine)
    bool reloading = false;
    int reload_ticks_left = 0;
    int cooldown_ticks_left = 0;
    bool aiming = false;
    bool zoom = false; // aiming a scoped row (the decoded scope FOV applies)
    float zoom_fov = 0.0f;
    std::uint64_t shots = 0;
    std::uint64_t shot_sequence = 0; // increments per trigger pull (presentation edge)
    int last_hit_kind = -1;          // JcCombatHitKind as int (-1: no hit yet)
    std::uint64_t last_hit_id = 0;
    float last_hit_distance = 0.0f;
    std::string last_muzzle_effect; // decoded fireeffectid1 of the last shot
    int last_fire_sound_id = -1;    // decoded soundfireid of the last shot
    float health = kJcDefaultMaxHealth;
    float max_health = kJcDefaultMaxHealth;
    float armour = 0.0f;
    bool dead = false;
    std::uint64_t deaths = 0;
    std::uint64_t destroyed_actors = 0;
    std::uint64_t last_destroyed_spawn_index = kInvalidSpawnIndex;
    std::string last_destroyed_lod;
    // FNV-1a over the combat state hash then the player damageable hash.
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCCombatSnapshot &lhs, const JCCombatSnapshot &rhs) noexcept {
        return lhs.weapon_id == rhs.weapon_id && lhs.weapon_name == rhs.weapon_name &&
               lhs.ammo == rhs.ammo && lhs.magazine == rhs.magazine &&
               lhs.reloading == rhs.reloading && lhs.reload_ticks_left == rhs.reload_ticks_left &&
               lhs.cooldown_ticks_left == rhs.cooldown_ticks_left && lhs.aiming == rhs.aiming &&
               lhs.zoom == rhs.zoom && lhs.zoom_fov == rhs.zoom_fov && lhs.shots == rhs.shots &&
               lhs.shot_sequence == rhs.shot_sequence && lhs.last_hit_kind == rhs.last_hit_kind &&
               lhs.last_hit_id == rhs.last_hit_id &&
               lhs.last_hit_distance == rhs.last_hit_distance &&
               lhs.last_muzzle_effect == rhs.last_muzzle_effect &&
               lhs.last_fire_sound_id == rhs.last_fire_sound_id && lhs.health == rhs.health &&
               lhs.max_health == rhs.max_health && lhs.armour == rhs.armour &&
               lhs.dead == rhs.dead && lhs.deaths == rhs.deaths &&
               lhs.destroyed_actors == rhs.destroyed_actors &&
               lhs.last_destroyed_spawn_index == rhs.last_destroyed_spawn_index &&
               lhs.last_destroyed_lod == rhs.last_destroyed_lod && lhs.state_hash == rhs.state_hash;
    }
};

// W6.4 agent AI read-out (one block on the phase-12 snapshot): the managed
// population census, per-state counts and one minimal row per agent in
// ascending spawn-index order. `state_hash` is the canonical hash of the
// agent runtime state (also appended to the session hash tail).
struct JCAgentSnapshotRow {
    std::uint64_t spawn_index = kInvalidSpawnIndex;
    std::uint8_t activity = 0; // JcAgentActivity
    std::int32_t faction = -1;
    float aim_yaw = 0.0f;
    float aim_pitch = 0.0f;
    bool moving = false;
    bool firing = false;
    float health = 0.0f;
    std::uint8_t anim_state = 0; // JcAnimState
    float anim_time = 0.0f;

    friend bool operator==(const JCAgentSnapshotRow &lhs, const JCAgentSnapshotRow &rhs) noexcept {
        return lhs.spawn_index == rhs.spawn_index && lhs.activity == rhs.activity &&
               lhs.faction == rhs.faction && lhs.aim_yaw == rhs.aim_yaw &&
               lhs.aim_pitch == rhs.aim_pitch && lhs.moving == rhs.moving &&
               lhs.firing == rhs.firing && lhs.health == rhs.health &&
               lhs.anim_state == rhs.anim_state && lhs.anim_time == rhs.anim_time;
    }
};

struct JCAgentSnapshot {
    std::size_t managed = 0;     // agents with a runtime entry
    std::size_t dead = 0;        // managed agents whose brain is Dead
    std::size_t over_budget = 0; // spawned agents left inert by the population cap
    // Counts by JcAgentActivity ordinal (index 5 = dead).
    std::array<std::size_t, kJcAgentActivityCount> state_counts{};
    std::vector<JCAgentSnapshotRow> rows; // ascending spawn index
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCAgentSnapshot &lhs, const JCAgentSnapshot &rhs) noexcept {
        if (lhs.managed != rhs.managed || lhs.dead != rhs.dead ||
            lhs.over_budget != rhs.over_budget || lhs.state_counts != rhs.state_counts ||
            lhs.state_hash != rhs.state_hash || lhs.rows.size() != rhs.rows.size()) {
            return false;
        }
        for (std::size_t i = 0; i < lhs.rows.size(); ++i) {
            if (!(lhs.rows[i] == rhs.rows[i])) {
                return false;
            }
        }
        return true;
    }
};

// W6.5 projectile read-out (one block on the phase-12 snapshot): the live
// projectile census and one minimal row per live projectile in ascending id
// order. `state_hash` is the projectile manager's canonical hash (also
// appended to the session hash tail). `last_impact_effect`/`last_impact_sound_id`
// mirror the most recent impact's material record for presentation.
struct JCProjectileSnapshotRow {
    std::uint32_t id = 0;
    std::uint8_t kind = 0;      // JcProjectileKind
    std::uint8_t placement = 0; // JcExplosivePlacement
    std::int32_t weapon_id = -1;
    std::array<float, 3> position{};
    std::array<float, 3> velocity{};
    float travel = 0.0f;
    std::uint32_t ticks = 0;
    std::uint32_t fuse_ticks_left = 0;
    float area_radius = 0.0f;

    friend bool operator==(const JCProjectileSnapshotRow &lhs,
                           const JCProjectileSnapshotRow &rhs) noexcept {
        return lhs.id == rhs.id && lhs.kind == rhs.kind && lhs.placement == rhs.placement &&
               lhs.weapon_id == rhs.weapon_id && lhs.position == rhs.position &&
               lhs.velocity == rhs.velocity && lhs.travel == rhs.travel && lhs.ticks == rhs.ticks &&
               lhs.fuse_ticks_left == rhs.fuse_ticks_left && lhs.area_radius == rhs.area_radius;
    }
};

struct JCProjectileSnapshot {
    std::size_t live = 0;
    std::uint32_t next_id = 1;
    bool grenades_enabled = true;
    std::uint64_t spawned = 0;
    std::uint64_t refused = 0;
    std::uint64_t impacts = 0;
    std::uint64_t explosions = 0;
    std::uint64_t expired = 0;
    std::string last_impact_effect;
    int last_impact_sound_id = -1;
    std::vector<JCProjectileSnapshotRow> rows; // ascending id
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCProjectileSnapshot &lhs,
                           const JCProjectileSnapshot &rhs) noexcept {
        if (lhs.live != rhs.live || lhs.next_id != rhs.next_id ||
            lhs.grenades_enabled != rhs.grenades_enabled || lhs.spawned != rhs.spawned ||
            lhs.refused != rhs.refused || lhs.impacts != rhs.impacts ||
            lhs.explosions != rhs.explosions || lhs.expired != rhs.expired ||
            lhs.last_impact_effect != rhs.last_impact_effect ||
            lhs.last_impact_sound_id != rhs.last_impact_sound_id ||
            lhs.state_hash != rhs.state_hash || lhs.rows.size() != rhs.rows.size()) {
            return false;
        }
        for (std::size_t i = 0; i < lhs.rows.size(); ++i) {
            if (!(lhs.rows[i] == rhs.rows[i])) {
                return false;
            }
        }
        return true;
    }
};

// W6.6 ragdoll read-out (one block on the phase-12 snapshot): one row per
// ragdoll in ascending spawn index. `pose_hash` is the canonical warm-state
// hash of the pure pose (also folded into the session hash tail). `parts`
// carries the 11 pure part poses in decoded lane order for the bone/box driver.
struct JCRagdollSnapshotPart {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)

    friend bool operator==(const JCRagdollSnapshotPart &lhs,
                           const JCRagdollSnapshotPart &rhs) noexcept {
        return lhs.position == rhs.position && lhs.rotation == rhs.rotation;
    }
};

struct JCRagdollSnapshotRow {
    std::uint64_t spawn_index = kInvalidSpawnIndex;
    std::uint32_t logical_index = 0;
    bool active = false;
    std::uint64_t pose_hash = 0;
    std::array<JCRagdollSnapshotPart, kJCRagdollPartCount> parts{};

    friend bool operator==(const JCRagdollSnapshotRow &lhs,
                           const JCRagdollSnapshotRow &rhs) noexcept {
        return lhs.spawn_index == rhs.spawn_index && lhs.logical_index == rhs.logical_index &&
               lhs.active == rhs.active && lhs.pose_hash == rhs.pose_hash && lhs.parts == rhs.parts;
    }
};

struct JCRagdollSnapshot {
    std::size_t count = 0;
    std::size_t active = 0;
    std::vector<JCRagdollSnapshotRow> rows; // ascending spawn index
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCRagdollSnapshot &lhs, const JCRagdollSnapshot &rhs) noexcept {
        if (lhs.count != rhs.count || lhs.active != rhs.active ||
            lhs.state_hash != rhs.state_hash || lhs.rows.size() != rhs.rows.size()) {
            return false;
        }
        for (std::size_t i = 0; i < lhs.rows.size(); ++i) {
            if (!(lhs.rows[i] == rhs.rows[i])) {
                return false;
            }
        }
        return true;
    }
};

// W7.3 native drive configuration for one registry vehicle. Until a
// per-vehicle powertrain is decoded into the registry, the session uses these
// documented placeholders: the chassis is a native box proxy (the same
// 1.0/0.4/2.0 half extents as the Jolt backend fixture), the wheels follow
// the reference four-wheel layout (front pair steerable at +z, rear pair
// driven at -z) and the engine curves are the decoded section 7.12 Sheldon
// row applied as a placeholder powertrain (the VALUES are decoded; applying
// them to every vehicle is a labelled NATIVE choice). Every field is
// overridable per vehicle through JCGameSession::set_vehicle_drive_config.
//
// Determinism boundary (labelled): the drive step uses the fixed 1/120 s
// session dt and no wall clock. The PURE engine model
// (src/physics/vehicle_engine.hpp: RPM/clutch/gear and the axle force) is the
// deterministic authority and hashes exactly its state fields. Jolt
// integrates the chassis (the NATIVE substrate of plan section 7.1 option B):
// deterministic within one build and platform, not guaranteed bit-identical
// across platforms. Checkpoint state carries the pure model fields plus the
// chassis pose/velocity readback; a restore never replays Jolt's solver.
struct JCVehicleDriveConfig {
    float chassis_mass = 1200.0f; // section 7.12 lave_028 default mass
    std::array<float, 3> chassis_half_extents{1.0f, 0.4f, 2.0f}; // NATIVE box proxy
    float chassis_lift = 1.0f;      // NATIVE: COM height above the spawn root
    JCVehicleEngineCurves engine{}; // jc_default_vehicle_engine_curves()
    float wheel_radius = 0.51f;     // section 7.12 authored wheel radius
    std::array<std::array<float, 3>, 4> wheel_positions{
        std::array<float, 3>{0.8f, -0.3f, 1.2f}, std::array<float, 3>{-0.8f, -0.3f, 1.2f},
        std::array<float, 3>{0.8f, -0.3f, -1.2f}, std::array<float, 3>{-0.8f, -0.3f, -1.2f}};
    float suspension_min_length = 0.04f;
    float suspension_max_length = 0.5f;
    float suspension_strength_kn_per_m = 30.0f; // section 7.12 lave_028 30 kN/m
    float suspension_damping_kn_s_per_m = 9.0f; // section 7.12 lave_028 9 kN·s/m
    float tire_friction = 0.55f;                // section 7.12 lave_028 friction
    float brake_torque = 1500.0f;
    float handbrake_torque = 1500.0f;
    float max_steer_angle = 0.6f; // section 7.12 lave_028 steering
    float wheel_mass = 20.0f;     // NATIVE wheel inertia input
};

// The decoded Sheldon powertrain row (docs/decoding-reference.md section
// 7.12) used as the placeholder engine for every vehicle. Provenance: the
// curve VALUES are decoded; applying this row when no per-vehicle powertrain
// is selected is a labelled NATIVE placeholder.
[[nodiscard]] JCVehicleEngineCurves jc_default_vehicle_engine_curves() noexcept;

// The documented native drive defaults above (engine filled from
// jc_default_vehicle_engine_curves).
[[nodiscard]] JCVehicleDriveConfig jc_default_vehicle_drive_config() noexcept;

// --- W8.1 floating bodies (docs/playability-plan.md W8.1) -------------------
//
// One registry vehicle's floating-body configuration. `model` is the pure
// authority model: the decoded pfxBoyancy model (sphere radius, Boyancy/Drag/
// SideArea, sphere centres) plus the body's mass/inertia/COM and the native
// damping rates (buoyancy_integration.hpp). The pfxBoyancy fields come from
// `jc_buoyancy_model_from_bytes` on the PFX payload (section 7.5) and the mass
// properties from the PFX rigid body (JCPhysicsRigidBodyDesc: mass, tensor
// diagonal, decoded COM pivot) — the association of a floating rigid body
// with its buoyancy block is the caller's (the payload carries no link
// evidence). `engine_enabled` turns on the
// decoded pfxBoatEngine propulsion (throttle/steer come from the mounted
// driver input); `hull` is the Jolt sea-chassis collision shape (a box proxy
// until the visual RBMDL hull is resolved), `shape_center_of_mass` its own COM
// for the OffsetCenterOfMassShape, `gravity_factor` the decoded 9.82/22 and
// `stable_ordinal` the vehicle stable slot. The pure step is the authority;
// the Jolt sea chassis is synchronized from it (the determinism boundary
// documented on buoyancy_integration.hpp).
struct JCFloatingBodyConfig {
    JCFloatingBodyModel model;
    bool engine_enabled = false;
    JCBoatEngineDesc engine;
    JCPhysicsBodyDesc hull; // shape fields; the sea chassis overrides the rest
    std::array<float, 3> shape_center_of_mass{};
    float gravity_factor = JCPhysicsSeaChassisDesc::kGravityFactor;
    std::uint32_t stable_ordinal = 0;
};

// W8.1 snapshot row for one floating vehicle (ascending spawn index). Plain
// read-out: the registry floating state plus its canonical row hash.
struct JCFloatingBodySnapshotRow {
    SpawnIndex vehicle = kInvalidSpawnIndex;
    bool active = false;
    std::uint32_t world_handle = kInvalidVehicleWorldHandle;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{};
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    float damp_val = 0.0f;
    float sum_volume = 0.0f;
    std::uint64_t ticks = 0;
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCFloatingBodySnapshotRow &lhs,
                           const JCFloatingBodySnapshotRow &rhs) noexcept {
        return lhs.vehicle == rhs.vehicle && lhs.active == rhs.active &&
               lhs.world_handle == rhs.world_handle && lhs.position == rhs.position &&
               lhs.rotation == rhs.rotation && lhs.linear_velocity == rhs.linear_velocity &&
               lhs.angular_velocity == rhs.angular_velocity && lhs.damp_val == rhs.damp_val &&
               lhs.sum_volume == rhs.sum_volume && lhs.ticks == rhs.ticks &&
               lhs.state_hash == rhs.state_hash;
    }
};

// W8.1 floating-body read-out (one block on the phase-12 snapshot): one row
// per registry floating body in ascending spawn-index order plus the
// aggregate canonical hash appended to the session hash tail after the route
// state.
struct JCFloatingBodySnapshot {
    std::size_t count = 0;
    std::size_t active = 0;
    std::vector<JCFloatingBodySnapshotRow> rows;
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCFloatingBodySnapshot &lhs,
                           const JCFloatingBodySnapshot &rhs) noexcept {
        if (lhs.count != rhs.count || lhs.active != rhs.active ||
            lhs.state_hash != rhs.state_hash || lhs.rows.size() != rhs.rows.size()) {
            return false;
        }
        for (std::size_t i = 0; i < lhs.rows.size(); ++i) {
            if (!(lhs.rows[i] == rhs.rows[i])) {
                return false;
            }
        }
        return true;
    }
};

// W7.2 vehicle seat read-out (one block on the phase-12 snapshot): the
// mounted seat, its world placement, the seat camera the Godot rig applies
// and the mounted-gun read-out. `state_hash` is the canonical mount state hash
// (also appended to the session hash tail). Inert (mounted false) before the
// first mount and after the last exit.
struct JCVehicleMountSnapshot {
    bool mounted = false;
    SpawnIndex vehicle = kInvalidSpawnIndex;
    std::int32_t seat = -1; // index into the vehicle's seat table
    JcVehicleSeatKind seat_kind = JcVehicleSeatKind::Driver;
    std::array<float, 3> seat_world{};        // world seat origin
    float seat_yaw = 0.0f;                    // seat facing yaw (radians)
    std::array<float, 3> occupant_position{}; // seat_world * translate(-pelvis)
    std::array<float, 3> camera_position{};
    float camera_yaw = 0.0f;
    float camera_pitch = 0.0f;
    bool gun_available = false;
    bool gun_has_limits = false;
    float gun_min_pitch = 0.0f;
    float gun_max_pitch = 0.0f;
    float gun_min_yaw = 0.0f;
    float gun_max_yaw = 0.0f;
    float gun_pitch_rate = 0.0f;
    float gun_yaw_rate = 0.0f;
    std::string gunner_clip;
    std::uint64_t enters = 0;
    std::uint64_t exits = 0;
    // --- W7.4 mounted-gun read-out (gunner seat) --------------------------------
    // The entered flag, the clamped world aim (yaw, elevation) and the decaying
    // recoil kick the camera adds to the elevation. `gun_muzzle` is the fire
    // origin (the decoded mount pivot) and `gun_forward` the unit aim
    // direction including the clamped recoil. `gun_shots`/`gun_cooldown_ticks`/
    // `gun_ammo` are the fire census (the M60 row has no magazine: ammo -1 is
    // unlimited; the table has no heat column, so heat stays unmodelled). The
    // weapon id/name identify the resolved row; the effect/sound ids stay the
    // decoded values (the Godot side resolves them natively). `gun_impact_*`
    // is the W6.5 material mapping of the last resolved shot's nearest hit.
    bool gun_entered = false;
    float gun_yaw = 0.0f;
    float gun_pitch = 0.0f;
    float gun_recoil = 0.0f;
    std::array<float, 3> gun_muzzle{};
    std::array<float, 3> gun_forward{0.0f, 0.0f, 1.0f};
    std::uint64_t gun_shots = 0;
    std::uint32_t gun_cooldown_ticks = 0;
    int gun_ammo = 0;
    int gun_weapon_id = -1;
    std::string gun_weapon_name;
    std::string gun_muzzle_effect;
    int gun_fire_sound_id = -1;
    std::string gun_impact_effect;
    int gun_impact_sound_id = -1;
    std::uint8_t gun_impact_material = 0; // JcSurfaceMaterial ordinal
    float gunner_pelvis_height = 0.0f;
    // W7.3 drive read-out (inert unless the driver seat is mounted and the
    // vehicle physics is active): the chassis pose/velocity and native engine
    // state from the attached physics world.
    JCVehiclePhysicsState physics;
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCVehicleMountSnapshot &lhs,
                           const JCVehicleMountSnapshot &rhs) noexcept {
        return lhs.mounted == rhs.mounted && lhs.vehicle == rhs.vehicle && lhs.seat == rhs.seat &&
               lhs.seat_kind == rhs.seat_kind && lhs.seat_world == rhs.seat_world &&
               lhs.seat_yaw == rhs.seat_yaw && lhs.occupant_position == rhs.occupant_position &&
               lhs.camera_position == rhs.camera_position && lhs.camera_yaw == rhs.camera_yaw &&
               lhs.camera_pitch == rhs.camera_pitch && lhs.gun_available == rhs.gun_available &&
               lhs.gun_has_limits == rhs.gun_has_limits && lhs.gun_min_pitch == rhs.gun_min_pitch &&
               lhs.gun_max_pitch == rhs.gun_max_pitch && lhs.gun_min_yaw == rhs.gun_min_yaw &&
               lhs.gun_max_yaw == rhs.gun_max_yaw && lhs.gun_pitch_rate == rhs.gun_pitch_rate &&
               lhs.gun_yaw_rate == rhs.gun_yaw_rate && lhs.gunner_clip == rhs.gunner_clip &&
               lhs.enters == rhs.enters && lhs.exits == rhs.exits &&
               lhs.gun_entered == rhs.gun_entered && lhs.gun_yaw == rhs.gun_yaw &&
               lhs.gun_pitch == rhs.gun_pitch && lhs.gun_recoil == rhs.gun_recoil &&
               lhs.gun_muzzle == rhs.gun_muzzle && lhs.gun_forward == rhs.gun_forward &&
               lhs.gun_shots == rhs.gun_shots && lhs.gun_cooldown_ticks == rhs.gun_cooldown_ticks &&
               lhs.gun_ammo == rhs.gun_ammo && lhs.gun_weapon_id == rhs.gun_weapon_id &&
               lhs.gun_weapon_name == rhs.gun_weapon_name &&
               lhs.gun_muzzle_effect == rhs.gun_muzzle_effect &&
               lhs.gun_fire_sound_id == rhs.gun_fire_sound_id &&
               lhs.gun_impact_effect == rhs.gun_impact_effect &&
               lhs.gun_impact_sound_id == rhs.gun_impact_sound_id &&
               lhs.gun_impact_material == rhs.gun_impact_material &&
               lhs.gunner_pelvis_height == rhs.gunner_pelvis_height &&
               lhs.physics.active == rhs.physics.active &&
               lhs.physics.world_handle == rhs.physics.world_handle &&
               lhs.physics.position == rhs.physics.position &&
               lhs.physics.rotation == rhs.physics.rotation &&
               lhs.physics.linear_velocity == rhs.physics.linear_velocity &&
               lhs.physics.engine_rpm == rhs.physics.engine_rpm &&
               lhs.physics.clutch_slip_rpm == rhs.physics.clutch_slip_rpm &&
               lhs.physics.clutch_transmitted_torque == rhs.physics.clutch_transmitted_torque &&
               lhs.physics.current_gear == rhs.physics.current_gear &&
               lhs.state_hash == rhs.state_hash;
    }
};

// W7.2 live mount state (the session's vehicle seat controller) plus the W7.4
// mounted-gun fire state. Marked/pure data: the seat table entry the player
// occupies, the mounted-gun aim state, the resolved mounted weapon and its own
// combat state (trigger/cooldown/magazine/spread RNG), the F edge tracker, the
// last solved world placements and the transition counters. Hashed at the
// session hash tail (after the ragdoll fields).
struct JCVehicleMountState {
    bool mounted = false;
    SpawnIndex vehicle = kInvalidSpawnIndex;
    std::int32_t seat = -1;
    JcVehicleSeat seat_data{};
    JcMountedGunState gun{};
    // W7.4: the mounted weapon row resolved from the seat table's authored
    // `mounted_weapon` name (borrowed from the session weapon table) and the
    // combat state that owns the trigger rules (cooldown, magazine, spread
    // RNG, muzzle/sound read-outs). Null/unconfigured without a weapon table.
    const JcWeaponRecord *mounted_weapon = nullptr;
    JcPlayerCombat gun_combat{};
    bool action_held = false; // filtered F bit of the previous tick (edge)
    std::array<float, 3> seat_world{};
    float seat_yaw = 0.0f;
    std::array<float, 3> occupant_position{};
    std::array<float, 3> exit_position{};
    JcSeatCamera camera{};
    std::uint64_t enters = 0;
    std::uint64_t exits = 0;
    // W7.3: the mounted vehicle's physics readback (inert until the drive loop
    // creates the Jolt vehicle). Mirrored into the snapshot and the hash tail.
    JCVehiclePhysicsState physics;

    // Canonical hash in fixed field order (mounted flag, vehicle, seat, seat
    // kind, the gun state hash, the F edge tracker, the world placements, the
    // counters, the W7.3 physics readback and -- W7.4 tail -- the mounted
    // gun's combat state hash). Identical states hash identically.
    std::uint64_t state_hash() const noexcept;
};

// W7.5 vehicle route read-out (one block on the phase-12 snapshot): the
// autopilot state the Godot driver maps (active/completed, waypoint progress,
// retry and recovery counters, the last drive input and the deterministic
// trace hash). `state_hash` is the route runtime's canonical hash (also
// appended to the session hash tail after the mount hash). Inert (all zero)
// before the first route; after a stop the last trace stays readable.
struct JCVehicleRouteSnapshot {
    bool active = false;
    bool completed = false;
    SpawnIndex vehicle = kInvalidSpawnIndex;
    std::size_t waypoint = 0;
    std::size_t waypoints = 0;
    std::uint32_t retries = 0;        // reverse retries (stuck recoveries)
    std::uint32_t recoveries = 0;     // re-plans serviced
    std::uint32_t waypoint_skips = 0; // skip-tier advances
    std::uint32_t stuck_count = 0;
    bool reversing = false;
    bool recovery_exhausted = false;
    float recovery_climb = 0.0f;
    std::array<float, 3> target{}; // current seek point
    float distance = 0.0f;         // to the route goal
    float heading_error = 0.0f;
    float target_speed = 0.0f;
    JCRouteDriveInput input{};
    std::uint64_t ticks = 0;
    std::uint64_t trace_hash = 0;
    std::uint64_t plan_hash = 0;
    std::uint8_t plan_retry_tier = 0;
    std::uint64_t completions = 0;
    std::uint64_t state_hash = 0;

    friend bool operator==(const JCVehicleRouteSnapshot &lhs,
                           const JCVehicleRouteSnapshot &rhs) noexcept {
        return lhs.active == rhs.active && lhs.completed == rhs.completed &&
               lhs.vehicle == rhs.vehicle && lhs.waypoint == rhs.waypoint &&
               lhs.waypoints == rhs.waypoints && lhs.retries == rhs.retries &&
               lhs.recoveries == rhs.recoveries && lhs.waypoint_skips == rhs.waypoint_skips &&
               lhs.stuck_count == rhs.stuck_count && lhs.reversing == rhs.reversing &&
               lhs.recovery_exhausted == rhs.recovery_exhausted &&
               lhs.recovery_climb == rhs.recovery_climb && lhs.target == rhs.target &&
               lhs.distance == rhs.distance && lhs.heading_error == rhs.heading_error &&
               lhs.target_speed == rhs.target_speed && lhs.input == rhs.input &&
               lhs.ticks == rhs.ticks && lhs.trace_hash == rhs.trace_hash &&
               lhs.plan_hash == rhs.plan_hash && lhs.plan_retry_tier == rhs.plan_retry_tier &&
               lhs.completions == rhs.completions && lhs.state_hash == rhs.state_hash;
    }
};

// W7.5 live route state: the driven vehicle, the planned polyline (the native
// planner's plan or an explicit waypoint list), the follower state, the goal,
// the completion token fed to the mission VM when the route arrives, and the
// re-plan/completion counters. Marked/pure data; hashed at the session hash
// tail after the mount state.
struct JCVehicleRouteState {
    bool active = false;
    bool completed = false;
    SpawnIndex vehicle = kInvalidSpawnIndex;
    std::array<float, 3> goal{};
    bool has_goal = false;
    // The VM objective the route was started against (auto-start); the route
    // stops when the current objective moves on.
    std::optional<std::size_t> objective_index;
    // Fed to the mission VM through process_token on completion (empty =
    // none; the original route-completion rule is undecoded).
    std::string completion_token;
    JCRoutePlan plan;
    JCRouteFollowState follow;
    JCRouteFollowConfig config;
    JCRouteDriveInput last_input;
    std::uint64_t replans = 0;
    std::uint64_t completions = 0;
    std::uint64_t started_tick = 0;
    std::uint64_t completed_tick = 0;

    // Canonical hash in fixed field order (flags, vehicle, goal, plan hash and
    // retry tier, the follower state hash, the last input, the counters and
    // ticks). Identical states hash identically; the inert state is stable.
    std::uint64_t state_hash() const noexcept;
};

// One read-only session snapshot (W0.1 phase 12; the JCGameStepResult
// analogue at session level). Rendering interpolates from it; it never
// mutates simulation. `current_objective_key` is the CObjective key of the
// current objective ("" when none is active); the objective counts are the
// active / satisfied (completed or force_completed) rows of the mission VM.
struct JCGameSnapshot {
    std::uint64_t tick = 0; // tick after the step that produced it (first step -> 1)
    JCGameFlowState flow = JCGameFlowState::Boot;
    std::uint8_t substates = kJCGameSubstateNone;
    JCPlayerState player{};
    bool mission_active = false;
    std::uint64_t mission_state_hash = 0; // 0 when no mission is active
    std::size_t objectives_active = 0;
    std::size_t objectives_satisfied = 0;
    std::string current_objective_key;
    std::size_t actors = 0;               // EntityRegistry record count
    std::uint64_t chunk_live = 0;         // streamer live count (0 when unattached)
    std::uint64_t checkpoints_served = 0; // serviced checkpoint count
    std::uint64_t state_hash = 0;         // canonical session hash of this state
    JcAnimCursor anim_cursor{};           // phase-9 player animation cursor (W3.3)

    // --- flight (W4.4) ---------------------------------------------------------
    // The freefall/parachute flight state (parachute.hpp). `flight_active` is
    // true only while a flight is in progress (a flight that reached Grounded
    // reads inactive; the on-foot controller resumes the next tick). The
    // remaining fields are the HUD/presentation read-outs the Godot driver
    // maps (game_root.gd); `flight_state_hash` is 0 when no flight exists.
    bool flight_active = false;
    std::uint8_t flight_phase = 0;       // JcFlightPhase as u8 (0 = Grounded/none)
    float flight_altitude_agl = 0.0f;    // m above the highest support (HUD ALT)
    float flight_speed = 0.0f;           // m/s player speed (|velocity|)
    bool flight_deploy_prompt = false;   // freefall & canopy not yet deployed
    bool flight_canopy_open = false;     // canopy_open > 0 (canopy visible)
    float flight_phase_time = 0.0f;      // s within the current flight phase (the
                                         // W4.5 clip driver wraps it into the
                                         // phase clip's duration; already inside
                                         // the canonical flight hash)
    int flight_turn = 0;                 // canopy steering (-1 left, +1 right, 0;
                                         // the W4.5 steering clip driver; already
                                         // inside the canonical flight hash)
    bool flight_braking = false;         // brake held (the W4.5 brake clip driver;
                                         // already inside the canonical flight hash)
    std::uint64_t flight_state_hash = 0; // canonical flight hash (0 when none)

    // --- water (W4.5) ----------------------------------------------------------
    // The water locomotion state (water_locomotion.hpp). `water_active` is
    // true only while the water state is Wading/Swimming (a None tick reads
    // inactive; the plain on-foot controller resumes the next tick). The
    // remaining fields are the presentation read-outs the Godot driver maps
    // (game_root.gd); `water_state_hash` is 0 when no water state exists.
    bool water_active = false;
    std::uint8_t water_state = 0;       // JcWaterState as u8 (0 = None)
    float water_depth = 0.0f;           // m of water at the feet location
    bool water_submerged = false;       // feet strictly below the water plane
    std::uint64_t water_state_hash = 0; // canonical water hash (0 when none)

    // --- W5.3 command state (tail) ----------------------------------------------
    // Transient flags the command realizer owns (restore = visible/vulnerable/
    // sighted; never saved) plus the deferred queues later steps consume:
    // movie_queue for W11 FMV playback, enable_actor_requests for the entity
    // registry wiring. Defaults are the documented restore state.
    bool hud_visible = true;
    bool rico_vulnerable = true;
    bool ai_sighted = true;
    std::size_t movie_queue = 0;
    std::size_t enable_actor_requests = 0;

    // --- W5.6 command side effects (tail) ---------------------------------------
    // HUD: the last show_hud subject (action icon / message identifier; "" before
    // any) for the W9 HUD. Movie: the FMV seam state (W11 plays it): the last
    // queued movie identifier and whether playback is requested. enable_actor:
    // requests applied to the EntityRegistry, requests with no resolvable actor,
    // and the registry's current disabled-actor count. Checkpoints: requests
    // submitted but not serviced yet.
    std::string hud_subject;
    std::string movie_subject;
    bool movie_playing = false;
    std::size_t enable_actor_applied = 0;
    std::size_t enable_actor_unresolved = 0;
    std::size_t actors_disabled = 0;
    std::size_t checkpoints_pending = 0;

    // --- W5.4 sequencer state (tail) -------------------------------------------
    // Presentation-only .seq timeline state (sequencer.hpp): the newest
    // active sequence's cursor and the camera/fade presentation the Godot
    // driver applies. Counters aggregate every started sequence. This never
    // feeds mission state (the mission VM owns the start token; the player
    // owns only the timeline).
    bool sequencer_active = false;
    std::size_t sequencer_entry_index = 0; // next unemitted entry
    std::uint64_t sequencer_tick = 0;      // fixed ticks since the sequence started
    std::size_t sequencer_events = 0;      // entries emitted (all sequences)
    std::size_t sequencer_actions = 0;     // action-kind entries emitted
    bool sequencer_camera = false;
    std::string sequencer_camera_name;
    std::array<float, 12> sequencer_camera_matrix{};
    bool sequencer_fade = false;
    bool sequencer_fade_to_black = true;
    float sequencer_fade_alpha = 0.0f;

    // --- W5.5 mission flow state (tail) ------------------------------------------
    // Objective HUD read-out (mission_flow.hpp): active objective key/text (the
    // text resolved from the attached mission CSV table), objective rows with
    // markers, counter progress and the outcome state machine. `mission_complete`
    // is the mission.complete flag (one-way; also mirrored by the "complete"
    // flow event the driver may apply). Empty/inert before a mission starts.
    MissionHudState mission_hud;

    // --- W6 combat state (tail) ---------------------------------------------------
    // The combat read-out (weapon/ammo/reload/aim/muzzle/hit) plus the player
    // health/armour/death and the destroyed-actor swap census.
    JCCombatSnapshot combat;

    // --- W6.4 agent AI state (tail) ----------------------------------------------
    // Population census, per-state counts and minimal per-agent rows
    // (ascending spawn index) from the deterministic agent AI runtime.
    JCAgentSnapshot agents;

    // --- W6.5 projectile state (tail) --------------------------------------------
    // Live projectile census, rows (ascending id), impact material read-out
    // and the manager's canonical hash.
    JCProjectileSnapshot projectiles;

    // --- W6.6 ragdoll state (tail) -----------------------------------------------
    // One row per death ragdoll (ascending spawn index) with its pure pose
    // hash.
    JCRagdollSnapshot ragdolls;

    // --- W7.2 vehicle seat state (tail) ------------------------------------------
    // The mounted seat read-out (seat world placement, occupant anchor, seat
    // camera, mounted-gun limits/rates/clip and the canonical mount hash).
    JCVehicleMountSnapshot vehicle;

    // --- W7.5 vehicle route state (tail) -----------------------------------------
    // The autopilot read-out (waypoint progress, retry/recovery counters, the
    // last drive input and the deterministic trace hash).
    JCVehicleRouteSnapshot vehicle_route;

    // --- W8.1 floating-body state (tail) -----------------------------------------
    // One row per registry floating body (ascending spawn index) with the pure
    // authority pose/velocities and the aggregate canonical hash.
    JCFloatingBodySnapshot floating_bodies;

    // --- W8.3 water contact presentation (tail) ----------------------------------
    // The events extracted from this tick's water read-out, projectile impacts
    // and floating-body rows (water_fx.hpp), with the per-kind counts and the
    // block's canonical hash. Presentation-only: the Godot driver maps each
    // event to a particle one-shot and an optional splash sound.
    JcWaterFxSnapshot water_fx;

    // Value equality on all fields.
    friend bool operator==(const JCGameSnapshot &lhs, const JCGameSnapshot &rhs) noexcept {
        return lhs.tick == rhs.tick && lhs.flow == rhs.flow && lhs.substates == rhs.substates &&
               jc_player_state_equal(lhs.player, rhs.player) &&
               lhs.mission_active == rhs.mission_active &&
               lhs.mission_state_hash == rhs.mission_state_hash &&
               lhs.objectives_active == rhs.objectives_active &&
               lhs.objectives_satisfied == rhs.objectives_satisfied &&
               lhs.current_objective_key == rhs.current_objective_key && lhs.actors == rhs.actors &&
               lhs.chunk_live == rhs.chunk_live &&
               lhs.checkpoints_served == rhs.checkpoints_served &&
               lhs.state_hash == rhs.state_hash &&
               jc_anim_cursor_equal(lhs.anim_cursor, rhs.anim_cursor) &&
               lhs.flight_active == rhs.flight_active && lhs.flight_phase == rhs.flight_phase &&
               lhs.flight_altitude_agl == rhs.flight_altitude_agl &&
               lhs.flight_speed == rhs.flight_speed &&
               lhs.flight_deploy_prompt == rhs.flight_deploy_prompt &&
               lhs.flight_canopy_open == rhs.flight_canopy_open &&
               lhs.flight_phase_time == rhs.flight_phase_time &&
               lhs.flight_turn == rhs.flight_turn && lhs.flight_braking == rhs.flight_braking &&
               lhs.flight_state_hash == rhs.flight_state_hash &&
               lhs.water_active == rhs.water_active && lhs.water_state == rhs.water_state &&
               lhs.water_depth == rhs.water_depth && lhs.water_submerged == rhs.water_submerged &&
               lhs.water_state_hash == rhs.water_state_hash && lhs.hud_visible == rhs.hud_visible &&
               lhs.rico_vulnerable == rhs.rico_vulnerable && lhs.ai_sighted == rhs.ai_sighted &&
               lhs.movie_queue == rhs.movie_queue &&
               lhs.enable_actor_requests == rhs.enable_actor_requests &&
               lhs.hud_subject == rhs.hud_subject && lhs.movie_subject == rhs.movie_subject &&
               lhs.movie_playing == rhs.movie_playing &&
               lhs.enable_actor_applied == rhs.enable_actor_applied &&
               lhs.enable_actor_unresolved == rhs.enable_actor_unresolved &&
               lhs.actors_disabled == rhs.actors_disabled &&
               lhs.checkpoints_pending == rhs.checkpoints_pending &&
               lhs.sequencer_active == rhs.sequencer_active &&
               lhs.sequencer_entry_index == rhs.sequencer_entry_index &&
               lhs.sequencer_tick == rhs.sequencer_tick &&
               lhs.sequencer_events == rhs.sequencer_events &&
               lhs.sequencer_actions == rhs.sequencer_actions &&
               lhs.sequencer_camera == rhs.sequencer_camera &&
               lhs.sequencer_camera_name == rhs.sequencer_camera_name &&
               lhs.sequencer_camera_matrix == rhs.sequencer_camera_matrix &&
               lhs.sequencer_fade == rhs.sequencer_fade &&
               lhs.sequencer_fade_to_black == rhs.sequencer_fade_to_black &&
               lhs.sequencer_fade_alpha == rhs.sequencer_fade_alpha &&
               lhs.mission_hud == rhs.mission_hud && lhs.combat == rhs.combat &&
               lhs.agents == rhs.agents && lhs.projectiles == rhs.projectiles &&
               lhs.ragdolls == rhs.ragdolls && lhs.vehicle == rhs.vehicle &&
               lhs.vehicle_route == rhs.vehicle_route &&
               lhs.floating_bodies == rhs.floating_bodies && lhs.water_fx == rhs.water_fx;
    }
};

// --- the session ---------------------------------------------------------------

// The deterministic game session (plan W0.1). Move-only ownership of the
// service graph; non-copyable and non-movable because the composed sinks
// capture member addresses (the documented sink contract). Built ONLY
// through create(), which returns a heap session (the unique_ptr is the
// stable-address home for the sink-capturing members).
//
// Canonical session hash (phase 11, fixed field order — no map iteration):
// tick, flow state, sub-states, player state (position, velocity, event
// flags), mission-active flag, mission state hash, entity registry hash,
// spawn realizer hash, world-command consumer hash, command realizer hash,
// checkpoint service hash, chunk streamer hash, audio director hash,
// physics-attached flag + body count, terrain-attached
// flag + terrain body handle + terrain plan canonical hash, and — W3.3 —
// the player animation cursor (jc_anim_cursor_hash: state byte,
// time_in_state IEEE-754 bits, tick). The cursor is in the hash so a
// restored run that reproduces the same play reproduces the same hash; the
// checkpoint CAPTURE set itself is caller-provided (set_checkpoint_capture —
// structured JCStateRecordSet records; save_system.hpp owns the record
// kinds), so the cursor's persistence kind is a save-system follow-up, not
// a session change (documented on anim_state.hpp). W4.4 appends the flight
// presence flag + the flight state hash (jc_flight_state_hash; 0 when no
// flight) at the END, so the field order stays stable without a flight.
// W4.5 appends the water presence flag + the water state hash
// (jc_water_state_hash; 0 when no water state exists) after the flight fields
// — the tail order is: flight, water. W5.4 appends the sequencer fields ONLY
// while a sequence is active (one marker, then each started sequence's
// active flag and SequencerPlayer state hash in row order), so an inactive
// session keeps its pre-W5.4 hash. W5.5 appends the mission flow fields (one
// marker, then MissionFlow's canonical hash) ONLY while the flow is not
// pristine (no outcome, movie or failure state observed), so a mission whose
// flow state is unchanged keeps its pre-W5.5 hash. W6.2/W6.3 append the combat
// fields ALWAYS at the very end: the player combat state hash, the player
// damageable hash, the death counter, the destroyed-actor counter and the last
// destroyed spawn index + `.lod` label. The tail order is: flight, water,
// sequencer (while active), mission flow (while non-pristine), combat.
// W6.4 appends the agent AI runtime hash after the combat fields (always), so
// the tail order is combat, agents. W6.5 appends the projectile manager hash
// after the agent runtime and W6.6 the ragdoll runtime hash after it (both
// always). W7.2 appends the vehicle mount state hash after the ragdoll runtime
// (always), so the final tail order is combat, agents, projectiles, ragdolls,
// vehicle mount. W7.5 appends the route state hash, W8.1 the floating-body
// aggregate hash and W8.3 the water contact block hash after them (all
// always), so the final tail order is ..., vehicle mount, vehicle route,
// floating bodies, water fx. The W8.3 block is presentation data derived from
// the same tick's simulation state; its edge tracker is not checkpointed
// (documented on water_fx.hpp), so a restored run may drop one exit event but
// never re-enters spuriously (the W4.5 water_ticks counter gates the enter
// edge).
// The Jolt world's INTERNAL state has no public hash API, so it contributes
// only the attached flag + body count (labelled limit; Jolt determinism is
// gated by the jc_physics_world tests). Identical input sequences produce
// identical hashes.
class JCGameSession {
public:
    // Creates a session: validates the spawn floats, builds the player
    // controller over the session-owned collision world (spawn position
    // (spawn_x, feet_y + capsule feet offset, spawn_z), grounded) and the
    // checkpoint service with `policy`. Errors (invalid_argument): a
    // non-finite spawn float, or player controller creation failure.
    [[nodiscard]] static JCResult<std::unique_ptr<JCGameSession>>
    create(float spawn_x = 0.0f, float spawn_z = 0.0f, float feet_y = 0.0f,
           const JCCheckpointServicePolicy &policy = {});

    // Non-copyable and non-movable: the composed sinks capture member
    // addresses (spawn sink, command realizer, consumer).
    JCGameSession(const JCGameSession &) = delete;
    JCGameSession &operator=(const JCGameSession &) = delete;
    JCGameSession(JCGameSession &&) = delete;
    JCGameSession &operator=(JCGameSession &&) = delete;

    // --- attach (all BEFORE start_mission; borrowed, must outlive) ----------

    // Attaches the rigid-body world stepped in phase 7 (nullptr detaches).
    // Without an attached world phase 7 is a labelled no-op seam.
    void attach_physics_world(JCPhysicsWorld *world) noexcept { physics_ = world; }
    // Attaches the asset resolver the spawn realizer resolves through (a
    // null pointer detaches). Required for spawn realization at mission
    // start; without it spawn commands stay recorded in the consumer only.
    void attach_asset_resolver(const JCAssetResolver &resolver) noexcept { resolver_ = &resolver; }
    // Attaches the audio director the command realizer plays through (a null
    // pointer detaches). Required for the audio/HUD/status/teleport/
    // checkpoint/movie sinks and the completion-token feed.
    void attach_audio_director(JCAudioDirector *audio) noexcept { audio_ = audio; }
    // Attaches the chunk streamer advanced in phase 2 (a null pointer
    // detaches). The view is the player cell on the 64 m grid (labelled
    // native mapping) plus the mission focus cells (W1.5: the started
    // mission's objective/spawn positions — see focus_cells()). Without a
    // mission the view stays player-only (the pre-W1.5 behavior).
    void attach_chunk_streamer(JcChunkStreamer *streamer) noexcept { streamer_ = streamer; }

    // The mission focus cells of the phase-2 streaming view (W1.5; labelled
    // native focus policy): the started mission's objective + spawn positions
    // on the 64 m cell grid (definition order, deduplicated; the transform
    // position when present, else the marker; CObjective / CAgentSpawnPoint /
    // CVehicleSpawnPoint classes only). Empty without a mission.
    // Diagnostic/test surface — step() builds the view internally from the
    // same rule.
    [[nodiscard]] std::vector<JcChunkCell> focus_cells() const;

    // --- terrain (W1.3) ---------------------------------------------------------

    // Attaches one deterministic terrain world plan (runtime/world_terrain.hpp,
    // docs/playability-plan.md W1.3): stores the plan (diagnostics + the
    // canonical hash feed below) and — when a JCPhysicsWorld is attached —
    // adds the byte-quantized collision heightfield body (decision D1:
    // terrain collision is BYTE heights; the drawn u16 path is the bridge's
    // mesh concern) at the plan's section 1007 jolt offset on the terrain
    // stable slot (jc_stable_class_base(JCPhysicsBodyClass::terrain)). The
    // placement rules are the terrain_collision.hpp contract: the body
    // position IS the section 1007 offset terrain.origin - scene_origin
    // (scene_origin default {0,0,0} = absolute terrain-data coordinates), so
    // heightfield node (i, j) lands at offset + (i * node_spacing, height,
    // j * node_spacing).
    // W4.3 (player capsule ground support): once the plan is stored, the
    // session-owned capsule collision world gets the plan's capsule field
    // (decision D1 byte path — the field's Physics slot is the guest byte
    // model the plan builder forces): collision_world().set_terrain(field,
    // TerrainSourceSlot::Physics). The borrowed pointer targets the
    // session's own plan copy (the session owns the parsed field for as
    // long as it lives); the collision world only reads it during step().
    // Plans built on grids smaller than the decoded 512x512 carry an
    // unsampleable field (jc_terrain_sample_bilinear's contract): the
    // capsule simply has no terrain ground there (boxes still support).
    //
    // One-shot: a second attach is rejected (the heightfield body cannot be
    // removed at this stage; Jolt exposes no body removal). Without an
    // attached physics world the plan is stored, the capsule field is fed
    // and NO collision body is created (labelled: attach the world BEFORE
    // this call when the Jolt collision surface is needed; a later
    // attach_physics_world does not add a pending terrain).
    // Errors (invalid_argument): terrain already attached. Forwarded:
    // add_terrain_heightfield failures (nothing is stored on failure — the
    // call is atomic; the capsule field is not fed either). Outputs: the
    // terrain body handle, or kJCTerrainNoBody when no physics world was
    // attached.
    [[nodiscard]] JCResult<std::uint32_t> attach_terrain(const TerrainWorldPlan &plan);

    // True once attach_terrain() has stored a plan (the plan survives a
    // missing physics world; the collision body may not).
    [[nodiscard]] bool terrain_attached() const noexcept { return terrain_.has_value(); }

    // The terrain collision body handle, or kJCTerrainNoBody when no physics
    // world was attached at attach_terrain time (checkpoint/diagnostics +
    // the canonical hash feed).
    [[nodiscard]] std::uint32_t terrain_body() const noexcept {
        return terrain_body_valid_ ? terrain_body_ : kJCTerrainNoBody;
    }

    // The stored terrain plan (nullptr before attach_terrain; the pointed-to
    // plan lives as long as the session).
    [[nodiscard]] const TerrainWorldPlan *terrain_plan() const noexcept {
        return terrain_.has_value() ? &*terrain_ : nullptr;
    }

    // --- player collision + teleport (W4.3) ---------------------------------------

    // Feeds one static box proxy into the session-owned capsule collision
    // world (the player's collision surface). API-only seam (W4.3): nothing
    // else is wired yet — W1.4 scene assembly feeds prop boxes here later.
    // Forwards JCCapsuleCollisionWorld::add_static_box: mutate BEFORE
    // stepping (the player controller borrows the world). Errors
    // (invalid_argument): forwarded (non-finite floats, non-positive half
    // extents, zero-length rotation quaternion, or a full box pool).
    // Outputs: the box handle; collision resolution visits boxes in
    // insertion order (deterministic — the handle IS the list index).
    [[nodiscard]] JCResult<std::uint32_t> add_static_box(const JCStaticBoxDesc &desc);

    // Applies one teleport with spawn semantics (W4.3; labelled native
    // wiring over decoded records): `point` is the FEET position (the same
    // convention as create()'s spawn — the capsule centre lands at
    // point.y + the capsule feet offset), the velocity is zeroed and the
    // player is grounded (event flags false: the applied state describes a
    // fresh spawn, not a step outcome). The teleport position payload is
    // undefined until the W5 mission-token producer lands
    // (mission_tokens.hpp), so the application seam takes the decoded
    // record's position verbatim and never fabricates one. Phase 8 of
    // step() applies every recorded teleport request with a resolved
    // position through this method (see apply_recorded_teleports).
    // Errors (invalid_argument): a non-finite point component (nothing
    // changes). Outputs: the applied player state.
    [[nodiscard]] JCResult<JCPlayerState> apply_teleport(const JCWorldCommandTeleportPoint &point);

    // Registers one injected teleport position on the command realizer (the
    // subject -> world-position table the phase-8 teleport application
    // resolves recorded requests through — the configuration seam the W5
    // producer's teleport subjects will match). Requires an attached audio
    // director and a started mission (the realizer is built in
    // start_mission). Errors (invalid_argument): no command realizer, a
    // non-finite coordinate (rejected HERE so the phase-8 application can
    // never fail on a registered point), or the realizer's own validation
    // (empty or duplicate subject). Outputs: the stored index.
    [[nodiscard]] JCResult<std::size_t>
    register_teleport_point(const JCWorldCommandTeleportPoint &point);

    // Feeds one externally produced WorldCommand through the consumer (the
    // same drain the phase-2 VM path uses; the command is classified and
    // every wired sink fires). Injection seam (W4.3, labelled native
    // wiring): the teleport kind has no MissionRuntime producer yet
    // (mission_tokens.hpp — owner: W5 mission tokens), so this is how the
    // phase-8 teleport application is exercised end to end until the
    // producer lands; the command's tick/sequence fields come from the
    // producer verbatim (the seam never invents them). Errors
    // (invalid_argument): no consumer (before start_mission). Outputs: 1
    // (the command drained exactly once).
    [[nodiscard]] JCResult<std::size_t> inject_world_command(const WorldCommand &command);

    // --- flight (W4.4) ---------------------------------------------------------

    // Begins a freefall from a FEET position (the create()/apply_teleport
    // convention: the capsule centre lands at feet.y + the capsule feet
    // offset). Starts the native freefall/parachute controller (parachute.hpp,
    // the jcause N11.0 port); the session then runs it in phase 3 instead of
    // the on-foot capsule controller until the flight reaches Grounded.
    // `auto_deploy` selects the AGL auto-deploy trigger. The guidance arm is
    // evaluated HERE (session policy): terrain attached AND the terrain height
    // under the start below the water level (start-over-water); the target-
    // supplied half is checked when the flight world is built (attach terrain
    // BEFORE this call for guidance). Errors (invalid_argument): no player
    // controller, or a non-finite feet component (nothing changes). Outputs:
    // the applied player state (capsule centre).
    [[nodiscard]] JCResult<JCPlayerState> begin_flight(const std::array<float, 3> &feet_position,
                                                       bool auto_deploy = true);

    // Sets the decoded landing target the guidance law steers toward (the
    // session supplies it; the W5 teleport producer is a separate seam and is
    // NOT implemented here). Guidance engages only when the arm flag from
    // begin_flight is set AND this target is present. Errors
    // (invalid_argument): a non-finite component (nothing changes). Outputs:
    // whether guidance is armed (the target will engage).
    [[nodiscard]] JCResult<bool> set_flight_landing_target(const std::array<float, 3> &target);

    // Overrides the flight water plane (has_water=false disables water). When
    // never called, the flight water is the terrain plan's water level when
    // terrain is attached, else no water. Errors (invalid_argument): a
    // non-finite level with water enabled (nothing changes). Outputs: true.
    [[nodiscard]] JCResult<bool> set_flight_water(bool has_water, float level);

    // True only while a flight is in progress (a flight that reached Grounded
    // reads inactive; the on-foot controller resumes the next tick).
    [[nodiscard]] bool flight_active() const noexcept {
        return flight_.has_value() && flight_->phase != JcFlightPhase::Grounded;
    }

    // The live flight state (nullptr when no flight exists). Read-only; the
    // session owns it. Diagnostics/test surface.
    [[nodiscard]] const JcFlightState *flight_state() const noexcept {
        return flight_.has_value() ? &*flight_ : nullptr;
    }

    // --- water (W4.5) ----------------------------------------------------------

    // Overrides the water locomotion plane (has_water=false disables water).
    // When never called, the water plane is the terrain plan's water level
    // (kJCTerrainWaterLevelMeters) when terrain is attached, else no water.
    // The phase-3 water tick needs a terrain sample under the feet to engage
    // (no terrain -> the state stays None); the override only moves the plane.
    // Errors (invalid_argument): a non-finite level with water enabled
    // (nothing changes). Outputs: true.
    [[nodiscard]] JCResult<bool> set_water_locomotion(bool has_water, float level);

    // True only while the water state is Wading/Swimming (a None tick clears
    // the runtime; the plain on-foot controller resumes).
    [[nodiscard]] bool water_active() const noexcept {
        return water_.has_value() && water_->state != JcWaterState::None;
    }

    // The live water runtime (nullptr when no water state exists). Read-only;
    // the session owns it. Diagnostics/test surface.
    [[nodiscard]] const JcWaterRuntimeState *water_runtime() const noexcept {
        return water_.has_value() ? &*water_ : nullptr;
    }

    // --- vehicle seats (W7.2) ----------------------------------------------------

    // Enters one vehicle seat explicitly. `vehicle` must name a live registry
    // vehicle record whose decoded seat table has `seat`, and the seat must be
    // free (the record's occupant fields). While mounted the capsule
    // controller is suspended: the player state is pinned to the occupant
    // anchor (seat_world * translate(-posed_pelvis_local), docs section 7.14)
    // and the Drive/Enter/Exit animation states follow the F input. A gunner
    // seat also enters the mounted-gun aim state. Errors: out_of_range
    // (unknown spawn index or seat outside the table), invalid_argument (the
    // record is not a vehicle, the seat is occupied, or the seat has no
    // decoded matrix). Outputs: true.
    [[nodiscard]] JCResult<bool> enter_vehicle_seat(SpawnIndex vehicle, std::int32_t seat);

    // Enters the nearest free seat within kJCVehicleEnterRadius of the player
    // capsule centre (registry order ascending; the nearest seat wins, ties by
    // ascending spawn index then seat order). Outputs: true when mounted;
    // false (an ok no-op) when no seat is in range.
    [[nodiscard]] JCResult<bool> enter_nearest_vehicle_seat();

    // Exits the current seat: clears the record's occupant fields and places
    // the player at the recorded exit position (see the native exit policy in
    // the .cpp: the decoded data carries no exit position, docs section 2.8
    // seat lists are undecoded), velocity zeroed, not grounded. Outputs: true
    // when a seat was left; false when not mounted.
    [[nodiscard]] JCResult<bool> exit_vehicle_seat();

    // F toggle: exits when mounted, else enters the nearest seat. This is
    // what step() runs on the rising edge of kJCInputActionEnterExit.
    [[nodiscard]] JCResult<bool> toggle_vehicle_seat();

    [[nodiscard]] bool vehicle_mounted() const noexcept { return vehicle_mount_.mounted; }

    // The live mount state (nullptr when not mounted). Read-only; the session
    // owns it. Diagnostics/test surface.
    [[nodiscard]] const JCVehicleMountState *vehicle_mount() const noexcept {
        return vehicle_mount_.mounted ? &vehicle_mount_ : nullptr;
    }

    // Requests a mounted-gun aim (world yaw + pitch). In a gunner seat the
    // request is clamped to the decoded limits (or the labelled native
    // fallback) and rate-limited per fixed tick; other seats ignore it.
    // Errors (invalid_argument): a non-finite request while mounted in a
    // gunner seat (nothing changes). Outputs: true when the request was
    // applied (mounted in a gunner seat), false otherwise.
    [[nodiscard]] JCResult<bool> aim_mounted_gun(float world_yaw, float pitch);

    // --- vehicle drive (W7.3) ----------------------------------------------------

    // Overrides one registry vehicle's drive configuration (chassis mass/box/
    // lift, engine curves, wheels). Only meaningful before the vehicle's Jolt
    // constraint is created (the first driver-seat mount); later calls store
    // the config but do not rebuild the existing body. Errors: out_of_range
    // (unknown spawn index) or invalid_argument (not a vehicle). Outputs: true.
    [[nodiscard]] JCResult<bool> set_vehicle_drive_config(SpawnIndex vehicle,
                                                          const JCVehicleDriveConfig &config);

    // The stored drive configuration of one vehicle (nullptr when none was
    // stored: the defaults apply). Diagnostics/test surface.
    [[nodiscard]] const JCVehicleDriveConfig *vehicle_drive_config(SpawnIndex vehicle) const;

    // The drive readback of one vehicle (the registry record's W7.3 physics
    // state; nullptr for an unknown spawn index). Diagnostics/test surface.
    [[nodiscard]] const JCVehiclePhysicsState *vehicle_physics_state(SpawnIndex vehicle) const;

    // --- floating bodies (W8.1) -------------------------------------------------
    //
    // Configures one registry vehicle as a floating body: the decoded PFX
    // buoyancy model + mass properties, the optional boat engine and the Jolt
    // sea-chassis hull. Errors: out_of_range (unknown spawn index),
    // invalid_argument (not a vehicle, or a model the pure step rejects:
    // non-finite parameters, mass <= 0, ...). Outputs: true. The config may be
    // set before or after the vehicle's mission spawn is realized; the step
    // only runs for live registry vehicles.
    [[nodiscard]] JCResult<bool> set_floating_body_config(SpawnIndex vehicle,
                                                          const JCFloatingBodyConfig &config);

    // The stored floating-body configuration of one vehicle (nullptr when
    // none was stored). Diagnostics/test surface.
    [[nodiscard]] const JCFloatingBodyConfig *floating_body_config(SpawnIndex vehicle) const;

    // The floating-body runtime readback of one vehicle (the registry record's
    // W8.1 state; nullptr for an unknown spawn index). Diagnostics/test surface.
    [[nodiscard]] const JCFloatingBodyRuntimeState *floating_body_state(SpawnIndex vehicle) const;

    // --- vehicle route autopilot (W7.5) -----------------------------------------

    // Starts the route autopilot over an explicit world-space polyline: the
    // follower (route_follow.hpp) produces the drive input each fixed tick
    // independently of the player's seat, so the player can man a gunner seat
    // while the vehicle drives itself. `waypoints` must hold at least two
    // finite points; the vehicle must be a live registry vehicle. The route
    // state (waypoint, retries, recovery, trace) replaces any previous route.
    // Errors: out_of_range (unknown spawn index), invalid_argument (not a
    // vehicle, fewer than two waypoints, a non-finite point).
    [[nodiscard]] JCResult<bool>
    start_vehicle_route(SpawnIndex vehicle, const std::vector<std::array<float, 3>> &waypoints,
                        std::string completion_token = {});

    // Plans a native route to `goal` with the decoded retry tiers
    // (jc_plan_vehicle_route_with_retries over the session terrain, the
    // accepted static boxes and the optional `.rds` road graph) and starts the
    // autopilot over it. `roads` may be null. Outputs true when a route
    // started; false is the structured no-route case (the plan is retained on
    // the route state for diagnostics, nothing is driven). Errors:
    // out_of_range / invalid_argument as above, plus invalid_argument when no
    // terrain is attached or the planner rejects the inputs.
    [[nodiscard]] JCResult<bool> start_vehicle_route_to(SpawnIndex vehicle,
                                                        const std::array<float, 3> &goal,
                                                        const RdsFile *roads = nullptr,
                                                        std::string completion_token = {});

    // Stops the autopilot (the last trace and completion flags stay readable
    // on the route state). No-op when no route exists.
    void stop_vehicle_route() noexcept;

    // The live route state (nullptr before the first route). Read-only; the
    // session owns it. Diagnostics/test surface.
    [[nodiscard]] const JCVehicleRouteState *vehicle_route() const noexcept {
        return (vehicle_route_.active || vehicle_route_.completed ||
                !vehicle_route_.plan.points.empty())
                   ? &vehicle_route_
                   : nullptr;
    }

    // Sets the mission token fed to the VM when a route completes (empty =
    // none). The original route-completion rule is undecoded; the token is a
    // caller choice, never invented by the session.
    void set_vehicle_route_completion_token(std::string token) {
        vehicle_route_.completion_token = std::move(token);
    }

    // Attaches the decoded `.rds` road graph the auto-started route plans
    // over (borrowed; must outlive the session). nullptr detaches.
    void attach_road_graph(const RdsFile *roads) noexcept { road_graph_ = roads; }

    // --- combat (W6.2/W6.3) ------------------------------------------------------

    // Attaches the decoded weapon table (W6.1) the player combat resolves rows
    // through. Borrowed: it must outlive the session (the Godot bridge keeps
    // it in a member declared before the session). nullptr detaches and
    // disables firing; the combat state keeps its last loadout ids.
    void attach_weapon_table(const JcWeaponTable *table) noexcept { weapon_table_ = table; }

    // Attaches the decoded `.spg` navigation graph (W6.4) the agent AI patrols
    // and searches cover over. Takes ownership of the parsed graph (a copy is
    // cheap: positions + edges). Call before or after start_mission; agents
    // pick it up on their next AI tick. Without a graph agents use the native
    // random patrol disc and no authored cover.
    void attach_agent_navigation(JcAiGraph graph) noexcept { agent_nav_graph_ = std::move(graph); }

    // The attached agent navigation graph (nullptr when none). Read-only;
    // diagnostics/test surface.
    [[nodiscard]] const JcAiGraph *agent_navigation() const noexcept {
        return agent_nav_graph_.has_value() ? &*agent_nav_graph_ : nullptr;
    }

    // Sets the player loadout (weapon ids in slot order, each resolved in the
    // attached table). An empty list disables firing. Errors
    // (invalid_argument): no weapon table attached, or an id does not
    // resolve (nothing changes). Outputs: the slot count.
    [[nodiscard]] JCResult<std::size_t> set_combat_loadout(const std::vector<int> &weapon_ids);

    // The live player combat state (read-only; diagnostics/presentation).
    [[nodiscard]] const JcPlayerCombat &player_combat() const noexcept { return combat_; }

    // The player damageable core: health/armour (native defaults: 100/0),
    // the invulnerability flag (synced from the mission VM's rico_vulnerable
    // flag), death state and the destroyed-swap record.
    [[nodiscard]] const JcDamageable &player_damageable() const noexcept {
        return player_damageable_;
    }

    // Applies one damage event to the player (W6.3). Invulnerability is the
    // mission VM's rico_vulnerable flag (default vulnerable). A dying hit
    // increments the death counter and fails the mission once with "player
    // died" when a mission is active. Errors (invalid_argument): a non-finite
    // amount (nothing changes). Outputs: the applied split.
    [[nodiscard]] JCResult<JcDamageResult> damage_player(float amount, JcDamageSource source);

    // Applies one damage event to one registry actor (W6.3), honouring the
    // record's own invulnerability flag. On death the destroyed `.lod` swap is
    // recorded on the record (the mesh swap itself is the Godot presentation)
    // and the authored death tokens are fed into the mission VM through the
    // documented token path (MissionRuntime::process, drained through the
    // consumer) when a mission is active. Errors: out_of_range (unknown spawn
    // index), invalid_argument (non-finite amount; nothing changes). Outputs:
    // the applied split.
    [[nodiscard]] JCResult<JcDamageResult> damage_actor(SpawnIndex spawn_index, float amount,
                                                        JcDamageSource source);

    // Configures one registry actor's damageable profile: max health (the
    // decoded agent prototype 0x721305f0), the destroyed `.lod`/effect swap
    // record (CDamageableObject 0xd221db60 / 0x9f2757df) and the authored
    // death tokens (0x0de66400 / agent 0xa0cc3516). Current health is clamped
    // into the new max; the profile is stored through the registry.
    // Errors: out_of_range (unknown spawn index), invalid_argument (a
    // non-finite max). Outputs: the updated record.
    [[nodiscard]] JCResult<ActorRecord>
    configure_actor_damage(SpawnIndex spawn_index, float max_health,
                           const std::string &destroyed_lod = std::string(),
                           const std::string &destroyed_effect = std::string(),
                           const std::vector<std::string> &death_tokens = {});

    // --- projectiles / ragdolls (W6.5/W6.6) ------------------------------------

    // The live projectile manager (read-only; diagnostics/presentation/tests).
    [[nodiscard]] const JcProjectileManager &projectile_manager() const noexcept {
        return projectiles_;
    }

    // Detonates every armed remote explosive placed by this session (the
    // player's detonator input hook). Explosion damage is applied in the same
    // deterministic pass as a projectile impact. Outputs: the number
    // detonated.
    std::uint32_t detonate_remote_explosives();

    // Consumes one grenade-manager token ("grenade_enable"/"grenade_disable";
    // the W5.3 token classes). Returns true when the token was consumed.
    bool process_grenade_token(std::string_view token) noexcept;

    // The death ragdolls (read-only; diagnostics/presentation/tests), keyed by
    // the agent spawn index they belong to.
    [[nodiscard]] std::size_t ragdoll_count() const noexcept { return ragdolls_.size(); }
    [[nodiscard]] const JcRagdollInstance *ragdoll_for(SpawnIndex spawn_index) const noexcept;

    // Applies one captured warm state to the ragdoll of `state.logical_index`
    // (creating the instance when the session has none, e.g. after a restore).
    // Errors (invalid_argument): the warm state is malformed for the ragdoll.
    [[nodiscard]] JCResult<std::size_t> restore_ragdoll_warm_state(const JCRagdollWarmState &state);

    // Enables the optional main-thread Jolt mirror: when true and a physics
    // world is attached, each death also adds one Jolt ragdoll at the death
    // boundary (JCPhysicsWorld::add_ragdoll). Default false so headless
    // sessions and the existing baselines are untouched; the PURE pose state
    // remains the authority either way (the Jolt bodies are presentation).
    void set_ragdoll_physics_enabled(bool enabled) noexcept { ragdoll_physics_enabled_ = enabled; }
    [[nodiscard]] bool ragdoll_physics_enabled() const noexcept { return ragdoll_physics_enabled_; }

    // --- flow (W0.6) ----------------------------------------------------------

    [[nodiscard]] JCGameFlowState flow_state() const noexcept { return flow_; }
    [[nodiscard]] std::uint8_t substates() const noexcept { return substates_; }

    // Applies one flow event through the pure transition function. Errors
    // (invalid_argument): the state does not accept the event (nothing
    // changes). Outputs: the new flow state.
    [[nodiscard]] JCResult<JCGameFlowState> transition(JCGameEvent event);

    // Replaces the sub-state mask (unknown bits are ignored). Pure state:
    // the clock is not stopped (labelled native policy, see above).
    void set_substates(std::uint8_t mask) noexcept {
        substates_ = static_cast<std::uint8_t>(mask & kJCGameSubstateAll);
    }

    // --- mission ----------------------------------------------------------------

    // Starts one mission. Requires the FrontEnd flow state. Takes the
    // definition BY VALUE (MissionDefinition is move-only — its retained raw
    // tree carries unique_ptr children) and moves it into its home: the
    // spawn realizer when a resolver is attached (the realizer is bound to
    // exactly one definition for its lifetime), otherwise the session's own
    // storage. The MissionRuntime references that home (mission()->definition()
    // is always the live definition). Then builds the spawn path (spawn
    // realizer + sink) when a resolver is attached and the command realizer
    // when an audio director is attached, wires the consumer sinks, drains
    // the start_level() present-spawn commands through the consumer, and
    // moves FrontEnd -> Loading. Errors (invalid_argument): a flow state
    // other than FrontEnd (nothing changes). Outputs: the new flow state
    // (Loading). Total afterwards: the VM has no error path.
    [[nodiscard]] JCResult<JCGameFlowState> start_mission(MissionDefinition definition);

    // Feeds one external mission token through MissionRuntime::process and
    // drains the emitted commands through the consumer (the deferred-spawn,
    // trigger, timer-listen and dialog paths all run here). Errors
    // (invalid_argument): no mission is active. Outputs: the number of
    // commands the call emitted and drained.
    [[nodiscard]] JCResult<std::size_t> process_token(const MissionToken &token);

    // W11.1: reports the FMV player's natural end (`skipped` false) or skip
    // input (true) and lets the mission owner end the playing movie: the
    // MissionRuntime picks the authored stop/skip token for the first playing
    // CGuiFMVObject row, feeds it through the same token path as
    // process_token (MissionFlow observes it, so a playing -> stopped edge
    // counts as a finished movie) and drains the emitted commands. The movie
    // layer NEVER calls this itself: it only reports the presentation fact;
    // the session is the mission-state owner. Errors (invalid_argument): no
    // mission is active. Outputs: the end token and command count; with no
    // playing row it is an idempotent ok no-op (found=false).
    [[nodiscard]] JCResult<MissionMovieFinish> finish_playing_movie(bool skipped);

    // Registers one decoded `.seq` timeline under `name` (the mission's
    // authored sequence_file string, matched exactly when a sequencer starts).
    // Parses with jc_parse_sequence; a malformed payload is rejected and
    // nothing is stored (a duplicate name is replaced by the new timeline).
    // The session never loads files itself: the caller (the Godot bridge from
    // the archive content, or a C++ test) supplies the bytes. Errors:
    // invalid_argument for an empty name; malformed/other from the parser.
    // Outputs: the timeline's entry count.
    [[nodiscard]] JCResult<std::size_t> register_sequence(std::string name,
                                                          std::span<const std::uint8_t> bytes);

    // The mission runtime (nullptr when no mission is active; the pointed-to
    // runtime lives as long as the session).
    [[nodiscard]] const MissionRuntime *mission() const noexcept {
        return mission_.has_value() ? &*mission_ : nullptr;
    }

    // --- mission flow (W5.5) -------------------------------------------------------

    // Attaches the mission CSV text table the objective HUD resolves its text
    // from (a value copy; the mission `.csv` beside the `.bl`). Replaces any
    // previous table. The table is content, never simulation state, so it is
    // not part of the canonical hash.
    void set_mission_text(MissionCsvTable table) { mission_text_ = std::move(table); }
    [[nodiscard]] const MissionCsvTable &mission_text() const noexcept { return mission_text_; }

    // The mission flow state machine (nullptr when no mission is active). It
    // observes every VM call; the HUD snapshot is built from it.
    [[nodiscard]] const MissionFlow *mission_flow() const noexcept {
        return mission_flow_.has_value() ? &*mission_flow_ : nullptr;
    }

    // Requests mission completion explicitly (a decoded completion event
    // owner calls this; the all-objectives rule requests it automatically).
    // No-op without a mission.
    void request_mission_complete();

    // Fails the mission with a verbatim reason (player death W6, fail UI W11
    // or an engine token). No-op without a mission.
    void fail_mission(std::string reason);

    // Restores one serviced checkpoint into the mission flow + VM (W5.5): the
    // stored record set is applied through the save system's restore gate,
    // then the mission_flow record (when present) restores the flow outcome
    // and the full mission VM snapshot. The W5.4 sequence players are dropped
    // (a started sequence re-engages from its timeline start; the exact
    // mid-sequence cursor is presentation state, not VM state). The world and
    // command-consumer side effects are NOT rewound (documented bound).
    // Errors: checkpoint_not_found, the restore gate/format reasons, and
    // invalid_argument when no mission is active or the flow blob is rejected
    // (nothing is applied in that case). Outputs: the number of records
    // restored.
    [[nodiscard]] JCResult<std::size_t> restore_checkpoint(std::uint32_t checkpoint_id,
                                                           const JCStateRestoreGate &gate = {});

    // --- save slots (W11.6) ------------------------------------------------------
    // Captures the session's record set for a save slot: the caller-provided
    // checkpoint capture records, the live mission-flow record (flow outcome
    // + full VM snapshot; replaces any caller-provided mission_flow record)
    // when a mission is active, and one session_state record (tick, flow,
    // sub-states, player capsule state, animation cursor, water runtime; the
    // W7.2 vehicle mount is not captured — a documented restore bound).
    // Session-owned records use the reserved stable ids 0 (mission_flow) and
    // 0xFFFFFFFF (session_state); caller capture records keep their ids.
    // Deterministic: no wall clock, no map iteration; identical session
    // state produces an identical set (and jc_state_set_hash).
    [[nodiscard]] JCStateRecordSet capture_save_state() const;

    // Restores one serialized save-slot record set into this session. The
    // bytes go through the save system's full restore gate FIRST
    // (restore_enabled is required; the default gate refuses with
    // restore_not_requested), so a corrupt, foreign-backend or wrong-mission
    // set leaves the session untouched. On success the mission-flow record
    // restores the flow outcome + VM snapshot (the existing W5.5 path; the
    // W5.4 sequence players are dropped), then the session_state record
    // restores the fixed tick, flow/sub-state bytes, player capsule state,
    // animation cursor and water runtime. NOT restored (documented bounds):
    // an in-progress flight, the W5.4 sequence players, the checkpoint
    // service store/pending requests, the diagnostics counters, the W6
    // combat state and the W7.2 vehicle mount state. The synthetic
    // player_state record (health/armour/ammo/weapon) stays in the set but is
    // not applied: applying it to the W6
    // combat/damageable state is a follow-up. Errors: the save system's gate/format reasons,
    // invalid_argument when the set carries mission state without an active
    // mission or a record's values are out of range (nothing is applied).
    // Outputs: records applied.
    [[nodiscard]] JCResult<std::size_t> restore_save_state(std::span<const std::uint8_t> bytes,
                                                           const JCStateRestoreGate &gate = {});

    // Same restore from an already-decoded record set: re-encodes the set
    // (validation + payload hash) and forwards to the byte overload, so the
    // gate applies identically.
    [[nodiscard]] JCResult<std::size_t> restore_save_records(const JCStateRecordSet &records,
                                                             const JCStateRestoreGate &gate = {});

    // --- audio mapping -----------------------------------------------------------

    // Registers one play_audio mapping on the session's command realizer
    // (the sound -> bank slot table the realizer resolves through). Errors
    // (invalid_argument): no command realizer exists (attach an audio
    // director and start a mission first), or the realizer's own mapping
    // validation fails (empty sound, unset bank slot, duplicate sound).
    [[nodiscard]] JCResult<std::size_t>
    register_audio_mapping(const JCWorldCommandAudioMapping &mapping);

    // --- checkpoints ----------------------------------------------------------------

    // Submits one checkpoint request directly (the checkpoint service's
    // documented injected-request input). Errors: forwarded from
    // JCCheckpointService::submit (duplicate_checkpoint_id,
    // unknown_request_kind).
    [[nodiscard]] JCResult<std::size_t>
    submit_checkpoint_request(const JCCheckpointRequest &request);

    // Sets the record set captured at every phase-10 servicing boundary.
    // Validates eagerly (jc_serialize_state_records): an invalid set is
    // rejected here and the previous set is kept, so phase 10 servicing can
    // never fail on validation. Errors: forwarded save-system validation
    // reasons. Outputs: the number of records stored.
    [[nodiscard]] JCResult<std::size_t> set_checkpoint_capture(const JCStateRecordSet &records);

    [[nodiscard]] const JCCheckpointService &checkpoint_service() const noexcept {
        return checkpoint_service_;
    }

    // --- tick ------------------------------------------------------------------------

    // The current fixed-clock tick; starts at 0 and advances by exactly 1
    // per successful step(). Never reads a wall clock (plan section 6.1).
    [[nodiscard]] std::uint64_t tick() const noexcept { return tick_; }

    // The canonical session hash of the most recent step (0 before the
    // first step). Deterministic: identical input sequences -> identical
    // hashes.
    [[nodiscard]] std::uint64_t state_hash() const noexcept { return state_hash_; }

    // The phase-12 snapshot of the CURRENT state (read-only). step() returns
    // the same shape after each step; this accessor lets presentation code
    // (the Godot bridge) read the live command/queue state without stepping.
    [[nodiscard]] JCGameSnapshot current_snapshot() const { return build_snapshot(); }

    // Advances ONE fixed tick per the twelve-phase map above. Requires the
    // Playing flow state. Inputs: one JCInputFrame (filtered through the
    // allowed-inputs table in phase 1). Outputs: the phase-12 snapshot
    // (post-step tick, player state, canonical hash, session flags).
    // Errors (invalid_argument): a flow state other than Playing, a
    // non-finite player state (rejected BEFORE any phase mutates — nothing
    // mutates, the tick does not advance), or a forwarded composed-seam
    // error (unreachable on valid attached state; documented per phase).
    [[nodiscard]] JCResult<JCGameSnapshot> step(const JCInputFrame &frame);

    // --- inspection -------------------------------------------------------------------

    [[nodiscard]] const JCDiagnostics &diagnostics() const noexcept { return diagnostics_; }

    // W13.2 instrumentation switch: when disabled, step() feeds no counters
    // and no phase ticks (the per-phase wall timings stay presentation-only
    // either way). Instrumentation is PASSIVE: the simulation canonical hash
    // is identical with it on or off (the A/B determinism gate). Enabled by
    // default.
    [[nodiscard]] bool instrumentation_enabled() const noexcept { return instrumentation_enabled_; }
    void set_instrumentation_enabled(bool enabled) noexcept { instrumentation_enabled_ = enabled; }

    // W13.2 narrow counter accessor for seams outside the session (archive/
    // content cache, movie layer, batching): accumulates `delta` into the
    // session's diagnostics registry and returns the new value. A no-op
    // (returns 0) while instrumentation is disabled; never touches
    // simulation state. Errors: invalid_argument for an unknown counter.
    JCResult<std::uint64_t> note_instrumentation(JCDiagnosticCounter counter, std::uint64_t delta);

    // W13.2 presentation-only wall time of one phase (milliseconds): stored
    // outside the canonical hash (JCDiagnosticsPresentation), for overlays.
    void set_phase_wall_ms(JCDiagnosticPhase phase, double milliseconds) noexcept {
        diagnostics_.set_phase_wall_ms(phase, milliseconds);
    }

    [[nodiscard]] EntityRegistry &entity_registry() noexcept { return registry_; }
    [[nodiscard]] const EntityRegistry &entity_registry() const noexcept { return registry_; }

    // The session-owned capsule collision world (static boxes / terrain
    // ground sampling for the player controller). Mutate it BEFORE stepping.
    [[nodiscard]] JCCapsuleCollisionWorld &collision_world() noexcept { return collision_world_; }
    [[nodiscard]] const JCCapsuleCollisionWorld &collision_world() const noexcept {
        return collision_world_;
    }

    [[nodiscard]] const JCPlayerState &player_state() const noexcept { return player_->state(); }

    // The phase-9 player animation cursor (W3.3): the sim-side state the
    // Godot driver maps to clip name + seek (game_root.gd; mapping labelled
    // native — decoding-reference 3.4 deferred). Default-constructed (Idle,
    // time 0, tick 0) before the first step.
    [[nodiscard]] const JcAnimCursor &anim_cursor() const noexcept { return anim_cursor_; }

    // Replaces the player state wholesale (spawn, restore). Same contract as
    // JCPlayerController::set_state: stored verbatim; a non-finite state is
    // rejected at the next step() with invalid_argument (nothing mutates).
    void set_player_state(const JCPlayerState &state) noexcept { player_->set_state(state); }

    // The collected spawn sink report (nullptr when no resolver was attached
    // at mission start: no spawn path exists, spawn commands stay recorded
    // in the consumer only).
    [[nodiscard]] const JCSpawnSinkReport *spawn_report() const noexcept {
        return spawn_sink_.has_value() ? &spawn_sink_->report() : nullptr;
    }

    // The world-command consumer (nullptr before start_mission): the
    // classification record of every drained WorldCommand.
    [[nodiscard]] const JCWorldCommandConsumer *world_commands() const noexcept {
        return consumer_.has_value() ? &*consumer_ : nullptr;
    }

private:
    // Only create() constructs (it validates the spawn point and fills the
    // player controller).
    explicit JCGameSession(JCCheckpointServicePolicy policy);

    // Drains one emitted command list through the consumer (no-op when no
    // consumer exists — before start_mission).
    void drain_commands(const std::vector<WorldCommand> &commands);

    // Bridges the consumer's checkpoint effects recorded since the last call
    // into the checkpoint service (session-assigned ids, immediate kind —
    // labelled native policy). Returns false only on an impossible
    // submit failure (a fresh id cannot collide within one run).
    bool bridge_checkpoint_effects(std::uint64_t post_tick);

    // Applies the teleport requests the command realizer recorded since the
    // last call (phase 8, W4.3): every entry with a resolved position goes
    // through apply_teleport in recorded order (last wins); unresolved
    // entries (no registered point for the subject) stay recorded, never
    // dropped. W5.3: after applying, a destination clearly airborne over the
    // attached terrain starts a freefall/parachute flight
    // (kJcTeleportFlightClearanceMeters, native policy). Cannot fail:
    // register_teleport_point validated every coordinate's finiteness, and
    // apply_teleport's only rejection is a non-finite component. No-op
    // without a command realizer.
    void apply_recorded_teleports();

    // Applies the enable_actor requests the consumer recorded since the last
    // call (phase 8, W5.6) to the EntityRegistry. Target resolution (labelled
    // native): the request's source object as a registry slot first; else the
    // first record in ascending spawn-index order whose prototype reference
    // equals the request subject. Unresolved requests are counted and left in
    // the consumer's list, never dropped and never retried. No-op without a
    // consumer.
    void apply_recorded_enable_actors();

    // Advances the W5.4 sequencer players one fixed tick (phase 2, after the
    // mission VM block). Starts one player per MissionSequencerState row that
    // became started since the last call, resolving its authored
    // sequence_file against the registered timelines. W5.5 end hook: a player
    // that reached the timeline end calls MissionRuntime::finish_sequence for
    // its row (the decoded end-event list runs), so the VM's one-way started
    // flag is closed. Presentation-only otherwise: it never feeds mission
    // state.
    void advance_sequences();

    // Observes the VM after a call (MissionFlow::observe) when a mission is
    // active; no-op otherwise.
    void observe_mission_flow();

    // The record set serviced at checkpoint boundaries: the caller-captured
    // set plus the live mission_flow record (the flow state + full VM
    // snapshot) when a mission is active. Caller-provided mission_flow
    // records are replaced by the live one (stable_id 0), so the set always
    // carries at most one and it is always current. The blob is skipped when
    // it cannot be encoded (documented capacity bound).
    [[nodiscard]] JCStateRecordSet checkpoint_capture_for_service() const;

    // The canonical session hash (fixed field order; see the class comment).
    [[nodiscard]] std::uint64_t compute_state_hash() const noexcept;

    // Builds the phase-12 snapshot from the current state.
    [[nodiscard]] JCGameSnapshot build_snapshot() const;

    // Builds the JcFlightWorld the phase-3 flight tick samples through (W4.4):
    // the session-owned collision world (terrain), the effective water plane
    // (explicit override when set, else the terrain plan's water level when
    // terrain is attached, else no water) and the decoded landing target (only
    // when the guidance arm from begin_flight is set AND a target is stored).
    [[nodiscard]] JcFlightWorld build_flight_world() const noexcept;

    // Builds the JcWaterReading the phase-3 water tick evaluates through
    // (W4.5): the player's feet reference (capsule centre - feet offset), the
    // terrain height under the feet (the same bilinear sample the capsule
    // controller uses; has_terrain false when no terrain is attached or the
    // point is unsampleable) and the effective water plane (explicit override
    // when set, else the terrain plan's water level when terrain is attached).
    // Returns false when no water plane is defined (the phase-3 water tick
    // stays skipped).
    [[nodiscard]] bool build_water_reading(JcWaterReading &reading) const noexcept;

    // --- W7.2 vehicle seat helpers ------------------------------------------------
    // Applies the F edge (rising edge of kJCInputActionEnterExit on the
    // filtered frame): toggles the mount. Runs before the phase-3 player tick,
    // so the entering tick already suspends the capsule controller. In a
    // gunner seat it also drives the W7.4 mounted gun from the same frame: the
    // look axes request a clamped, rate-limited aim and the attack bit pulls
    // the trigger of the resolved mounted weapon. Cannot fail on valid session
    // state (the registry errors are impossible for a slot it just looked
    // up); a failed toggle leaves the mount unchanged.
    void update_vehicle_mount(const JCInputFrame &frame, std::uint64_t post_tick);
    // The vehicle yaw the mount solves against: the physics chassis facing
    // once the drive loop has a body, else the authored spawn transform.
    float vehicle_mount_yaw() const;
    // W7.4 mounted-gun input: look -> clamped aim at the named rates, then the
    // masked combat tick (attack/reload only) and the shot resolution from the
    // mount pivot (hitscan trace or persistent projectile by the decoded
    // bullet type). No-op outside a gunner seat.
    void update_mounted_gun(const JCInputFrame &frame, std::uint64_t post_tick);
    // Resolves the mounted weapon row by the seat table's authored name and
    // configures the gun combat state for it (idempotent per seat entry).
    void resolve_mounted_weapon();
    // The fire read-out after a resolved shot: the W6.5 material mapping of
    // the nearest hit into the gun state.
    void record_mounted_gun_impact(const JcShotResult &shot);
    // Finds the nearest free seat within kJCVehicleEnterRadius (registry
    // order ascending; nearest wins, ties by spawn index then seat order).
    // Fills vehicle/seat and returns true on success.
    [[nodiscard]] bool find_nearest_vehicle_seat(SpawnIndex &vehicle, std::int32_t &seat) const;
    // Re-solves the mount placement from the vehicle record's transform and
    // the seat entry: the seat world matrix, the occupant anchor and the seat
    // camera (the documented camera constants; view follows the gun aim on a
    // gunner seat, the seat facing otherwise).
    void solve_vehicle_mount();
    // Pins the suspended player state to the occupant anchor (position) with
    // zero velocity. Called every tick while mounted instead of the capsule
    // tick.
    void apply_vehicle_mount_player_state();

    // --- W7.3 vehicle drive helpers ----------------------------------------------
    // Creates the Jolt vehicle on the first driver mount (or re-attaches a
    // restored pending state), using the stored config or the defaults.
    // Returns false when no physics world is attached.
    bool ensure_vehicle_drive(SpawnIndex vehicle);
    // Steps the native RPM/clutch model for the mounted driver and feeds the
    // driver input + axle force into the attached world.
    void step_vehicle_drive(const JCInputFrame &frame);
    // Reads the chassis pose/velocity/engine state back after the physics
    // step and writes it into the registry record + the live mount state.
    void sync_vehicle_drive();
    // Copies the mounted vehicle's registry physics state into vehicle_mount_.
    void refresh_vehicle_mount_physics();
    // W7.3 checkpoint records (save_system.hpp vehicle_physics_state kind):
    // appended at the tail of a capture set, one per driven vehicle, and
    // applied on restore (registry state + the attached world when the
    // vehicle is still live there).
    void append_vehicle_physics_capture_records(JCStateRecordSet &records) const;
    bool apply_vehicle_physics_records(const JCStateRecordSet &records);
    // The stored config or the defaults (inserts the defaults on first use).
    const JCVehicleDriveConfig &drive_config_for(SpawnIndex vehicle);

    // --- W8.1 floating-body helpers ----------------------------------------------
    // The effective water plane for floating bodies (the water override, else
    // the terrain plan's water level); false when neither exists.
    [[nodiscard]] bool floating_water_level(float &level) const noexcept;
    // Runs the pure floating-body step for every configured vehicle (phase 3,
    // the vehicle phase) and stores the authority state in the registry. The
    // mounted driver's throttle/steering feed the boat engine; every other
    // floating vehicle gets zero input. A rejected step leaves the stored
    // state untouched.
    void step_floating_bodies(const JCInputFrame &frame);
    // Creates the Jolt sea chassis on first need and synchronizes its pose/
    // velocities from the pure authority state (phase 7, after the Jolt step).
    void sync_floating_bodies();
    // W8.1 checkpoint records (save_system.hpp floating_body_state kind):
    // appended at the tail of a capture set, one per active floating body, and
    // applied on restore (registry state + the attached sea chassis when the
    // session still owns it).
    void append_floating_body_capture_records(JCStateRecordSet &records) const;
    bool apply_floating_body_records(const JCStateRecordSet &records);
    // The phase-12 read-out: registry floating bodies in ascending spawn
    // index order plus the aggregate canonical hash (the session hash tail).
    [[nodiscard]] JCFloatingBodySnapshot build_floating_body_snapshot() const;

    // --- W8.3 water contact presentation helpers ----------------------------------
    // Extracts this tick's water presentation events (water_fx.hpp) from the
    // W4.5 water runtime, the W6.5 projectile water impacts recorded by
    // apply_projectile_events and the W8.1 floating-body rows, then stores the
    // block for the snapshot and the session hash tail. Deterministic; no
    // nodes, no audio (the Godot driver consumes the block).
    void step_water_fx(std::uint64_t post_tick);

    // --- W7.5 vehicle route helpers ---------------------------------------------
    // Steps the active route: follower input from the chassis pose, engine
    // model + Jolt input, re-plan on a retry request, completion feed. Runs
    // independently of the player's seat (phase 3c).
    void step_vehicle_route();
    // Re-plans the active route from the current pose to the stored goal with
    // the recovery climb ladder (retry tiers) and resets the follower.
    void replan_vehicle_route();
    // Marks the route complete and feeds the configured completion token to
    // the mission VM through process_token.
    void complete_vehicle_route();
    // Starts the native A1M1 autopilot mapping while the player mans a gunner
    // seat: the current objective marker is the goal (the original
    // engine-produced enter/exit tokens are the decoded evidence, the mapping
    // is native). One attempt per objective; a marker at the vehicle is not a
    // drive.
    void apply_vehicle_route_autostart(SpawnIndex vehicle);
    // The follower pose of one vehicle: chassis COM pose/velocity when the
    // Jolt body exists, the spawn transform otherwise, plus the terrain
    // ground samples for the slope pacing.
    [[nodiscard]] JCRouteVehiclePose route_vehicle_pose(SpawnIndex vehicle) const;
    // The current VM objective's route goal (marker first, then transform
    // position) and its objective row index; false when none is positioned.
    [[nodiscard]] bool mission_route_goal(std::array<float, 3> &goal,
                                          std::size_t &objective_index) const;
    // The accepted static boxes as planner OBBs (quaternion basis).
    [[nodiscard]] std::vector<JCRouteObstacle> route_obstacles() const;
    // Steps the native engine model for one vehicle and feeds the input + axle
    // force into the attached world (shared by the manual and route paths).
    void apply_vehicle_drive_input(SpawnIndex vehicle, const JCPhysicsVehicleInput &input);

    // --- W6 combat helpers -------------------------------------------------------
    // The trace world assembled from the capsule collision world (terrain +
    // the copied static box descriptions) and the entity registry (live,
    // enabled, undestroyed actors; agent capsules, native vehicle/object box
    // proxies).
    [[nodiscard]] JCCombatScene build_combat_trace_scene() const;

    // The phase-3 combat tick: steps the combat state machine, resolves a
    // fired shot / melee swing against the trace scene and lands the damage.
    void run_combat_tick(const JCInputFrame &frame, std::uint64_t post_tick);

    // Applies one resolved shot: direct pellet damage in pellet order, then
    // the decoded splash radius around the impact (explosion source) to every
    // other enabled actor.
    void apply_shot_damage(const JcShotResult &shot, const JcWeaponRecord &weapon,
                           std::uint64_t post_tick);

    // Applies one damage event to the player honouring the rico_vulnerable
    // flag; a dying hit counts the death and fails the mission once.
    [[nodiscard]] JCResult<JcDamageResult> apply_player_damage(float amount, JcDamageSource source,
                                                               std::uint64_t tick);

    // Applies one damage event to a registry actor and, on death, records the
    // destroyed swap and feeds the death tokens into the mission VM.
    [[nodiscard]] JCResult<JcDamageResult> apply_actor_damage(SpawnIndex spawn_index, float amount,
                                                              JcDamageSource source,
                                                              std::uint64_t tick);

    // Fall damage after the phase-3 player step (the impact speed is tracked
    // while airborne; the landing tick's own velocity is already zeroed).
    void apply_fall_damage(std::uint64_t post_tick);

    // Seeds registry damageable profiles from the decoded agent data of newly
    // realized spawns (phase 8).
    void apply_spawn_damage_profiles();

    // --- W6.4 agent AI helpers -------------------------------------------------
    // One managed agent: its brain, config, deterministic stream, behaviour
    // machines and presentation read-outs. Lives in a std::map so the node
    // address (and every graph pointer the machines hold) is stable.
    struct JcSessionAgent {
        SpawnIndex spawn_index = kInvalidSpawnIndex;
        Generation generation = kInvalidGeneration; // registry lifetime this brain follows
        JcAgentBrain brain;
        JcAgentConfig config;
        std::uint64_t rng_state = 0;
        std::int32_t faction = -1;
        int weapon_id = -1;
        bool hostile = false;
        float yaw = 0.0f;
        float aim_yaw = 0.0f;
        float aim_pitch = 0.0f;
        bool moving = false;
        bool firing = false;
        JcAnimState anim_state = JcAnimState::Idle;
        float anim_time = 0.0f;
        // Behaviour content (shared with the cache) and the name join. The
        // machines point into these; configure after the map insertion.
        std::shared_ptr<const JcFsmGraph> authored;
        std::shared_ptr<const JcCookedBehaviour> cooked;
        JcCookedAlignment alignment;
        JcBehaviourRuntime behaviour;
    };

    // Registers newly realized agent spawns (ascending spawn index, capped by
    // kJcAgentPopulationBudget) and attaches their behaviour graphs. Called at
    // the start of the phase-4 AI block.
    void sync_agent_runtime();
    // Steps every managed agent once (phase 4): squad alert, senses, brain,
    // movement, aim and fire resolution against the player/registry.
    void step_agent_runtime(std::uint64_t post_tick);
    // Canonical hash of the whole agent runtime in fixed order (ascending
    // spawn index): the tail contribution of the session hash and the
    // snapshot's agent block hash.
    [[nodiscard]] std::uint64_t agent_runtime_hash() const noexcept;
    // Resolves the authored/cooked behaviour of one agent reference through
    // the attached asset resolver (content-keyed cache). Misses stay labelled
    // (no behaviour attached), never fabricated.
    void attach_agent_behaviour(JcSessionAgent &agent, std::string_view reference);

    // --- W6.5/W6.6 runtime helpers ---------------------------------------------
    // Steps the persistent projectile manager one fixed tick and applies the
    // reported impacts/explosions (direct damage, splash with the documented
    // LOS rule, player damage) to the damageable core.
    void step_projectile_runtime(std::uint64_t post_tick);
    // Applies the events of one manager step (also used by the remote
    // detonator path).
    void apply_projectile_events(const std::vector<JcProjectileEvent> &events,
                                 std::uint64_t post_tick);
    // Starts the death ragdoll of one registry actor (agent kinds only) when it
    // has none yet: pure 11-part pose at the record position, deterministic
    // seed from spawn index + tick, optional Jolt mirror at this boundary.
    void spawn_ragdoll_for_actor(SpawnIndex spawn_index, std::uint64_t tick);
    // Steps every ragdoll once in ascending spawn index (pure pose state).
    void step_ragdoll_runtime();
    // Canonical hash of the ragdoll runtime in fixed order (count, then per
    // ragdoll in ascending spawn index: spawn index, logical index, active
    // flag, pose hash). Appended to the session hash tail.
    [[nodiscard]] std::uint64_t ragdoll_runtime_hash() const noexcept;
    // Appends one versioned warm-state record per live ragdoll (ascending
    // spawn index) unless the set already carries that logical index. Shared
    // by the save capture and the phase-10 checkpoint capture.
    void append_ragdoll_capture_records(JCStateRecordSet &records) const;

    // Member declaration order matters (destruction is the reverse of
    // declaration, so every borrower outlives its referent):
    //  - collision_world_ precedes player_ (the controller borrows the world);
    //  - registry_ precedes spawn_realizer_ (the realizer borrows the registry);
    //  - definition_ AND spawn_realizer_ precede mission_ (the runtime
    //    references the definition's home: the realizer's copy when a spawn
    //    path exists, the session's storage otherwise);
    //  - spawn_realizer_ precedes spawn_sink_; the consumer (last of the
    //    trio) is destroyed first, before the sinks it calls into.
    std::uint64_t tick_ = 0;
    JCGameFlowState flow_ = JCGameFlowState::Boot;
    std::uint8_t substates_ = kJCGameSubstateNone;
    // Action bits of the PREVIOUS raw (unfiltered) frame, for the pause
    // rising-edge toggle (W0.4 pause policy above). Deterministic
    // session state; replay-safe; not part of the canonical hash.
    std::uint32_t last_frame_actions_ = 0;

    JCCapsuleCollisionWorld collision_world_;   // owned
    std::optional<JCPlayerController> player_;  // borrows collision_world_
    EntityRegistry registry_;                   // owned
    const JCAssetResolver *resolver_ = nullptr; // borrowed
    MissionDefinition definition_;              // owned home (no-resolver path)
    std::optional<JCSpawnRealizer>
        spawn_realizer_;                    // owns a definition copy; borrows registry_/resolver_
    std::optional<JCSpawnSink> spawn_sink_; // borrows spawn_realizer_
    std::optional<MissionRuntime> mission_; // references the definition's home
    // W5.5 mission flow + CSV text. Declared AFTER mission_ so the flow (which
    // borrows the definition through the runtime's home) is destroyed first.
    std::optional<MissionFlow> mission_flow_;                // references the definition's home
    MissionCsvTable mission_text_;                           // content, not simulation state
    JCAudioDirector *audio_ = nullptr;                       // borrowed
    std::optional<JCWorldCommandRealizer> command_realizer_; // borrows audio_
    std::optional<JCWorldCommandConsumer> consumer_;         // sinks reference the members above

    JCPhysicsWorld *physics_ = nullptr;   // borrowed
    JcChunkStreamer *streamer_ = nullptr; // borrowed

    // Terrain (W1.3): the stored plan (value, owned) + the collision body
    // handle added to the attached physics world (kJCTerrainNoBody when no
    // world was attached at attach_terrain time). Declared after the borrowed
    // physics_ pointer: the body it names lives in the borrowed world, and
    // the plan is inert data with no lifetime constraint.
    std::optional<TerrainWorldPlan> terrain_;
    std::uint32_t terrain_body_ = kJCTerrainNoBody;
    bool terrain_body_valid_ = false;

    JCCheckpointService checkpoint_service_; // owned
    JCStateRecordSet checkpoint_capture_;    // owned (validated at set time)
    std::uint32_t next_checkpoint_id_ = 1;   // session-assigned request ids

    // Drain cursors for the deterministic counter feeds (phase 11): the
    // consumer checkpoint effects, spawn sink entries and command realizer
    // audio entries already counted.
    std::size_t last_checkpoint_effects_ = 0;
    std::size_t last_spawn_entries_ = 0;
    std::size_t last_audio_entries_ = 0;

    // Phase-8 teleport application cursor (W4.3): the command realizer's
    // teleport report entries already applied (or recorded unresolved —
    // both advance the cursor; an unresolved request is never re-applied
    // later). Session state like the counters above; replay-safe.
    std::size_t last_teleport_entries_ = 0;

    // Phase-8 enable_actor application cursor and outcome counters (W5.6):
    // consumer enable_actor effects already applied, requests that resolved a
    // registry actor, requests that resolved none. Session state like the
    // counters above; replay-safe.
    std::size_t last_enable_actor_effects_ = 0;
    std::size_t enable_actor_applied_ = 0;
    std::size_t enable_actor_unresolved_ = 0;

    // Phase-9 player animation cursor (W3.3; anim_state.hpp): advanced one
    // fixed tick per step (post-step player state + the filtered frame's
    // action bits), hashed in phase 11 and carried on the snapshot. Value
    // state; replay-safe; no allocation.
    JcAnimCursor anim_cursor_{};

    // Flight (W4.4; parachute.hpp): the live flight state (engaged by
    // begin_flight, stepped in phase 3 until Grounded, then cleared and handed
    // back to the on-foot controller). The landing target, the water override
    // and the guidance arm are the session-side policy inputs the flight world
    // is built from (build_flight_world). `flight_config_` is the native
    // default config (tests may not override it through the session). Value
    // state; replay-safe; no allocation beyond the borrowed collision world.
    std::optional<JcFlightState> flight_;
    std::optional<std::array<float, 3>> flight_landing_target_;
    bool flight_water_override_ = false; // an explicit set_flight_water was made
    bool flight_water_has_ = false;
    float flight_water_level_ = 0.0f;
    std::array<float, 3> flight_start_center_{}; // capsule centre at flight start
    bool flight_start_over_water_ = false;       // terrain under start < water
    bool flight_guided_armed_ = false;           // terrain attached && start over water
    JcFlightConfig flight_config_{};             // native defaults

    // Water (W4.5; water_locomotion.hpp): the live water runtime (engaged by
    // the phase-3 water tick while the state is Wading/Swimming, cleared on a
    // None tick and handed back to the plain on-foot controller). The water
    // override is the session-side policy input build_water_reading uses.
    // `water_config_` is the native default config (tests do not override it
    // through the session). Value state; replay-safe; no allocation.
    std::optional<JcWaterRuntimeState> water_;
    bool water_override_ = false; // an explicit set_water_locomotion was made
    bool water_has_ = false;
    float water_level_ = 0.0f;
    JcWaterConfig water_config_{}; // native defaults

    // W7.2 vehicle seat mount (vehicle_seat.hpp): the occupied seat entry, the
    // F edge tracker, the mounted-gun aim state, the last solved placements
    // and the transition counters. Value state; replay-safe; hashed at the
    // session hash tail after the ragdoll fields.
    JCVehicleMountState vehicle_mount_;

    // W7.3 vehicle drive: per-vehicle configuration (the registry record
    // carries the dynamic state) and the single Jolt vehicle the attached
    // world currently holds. The decoded stable-ordering rule makes the
    // vehicle chassis class a SINGLE slot (stable_order.hpp), so at most one
    // Jolt vehicle is created per world; mounting a different vehicle while
    // one exists keeps the W7.2 static mount path (documented bound).
    std::map<SpawnIndex, JCVehicleDriveConfig> vehicle_drive_configs_;
    SpawnIndex vehicle_drive_index_ = kInvalidSpawnIndex;
    // W8.1 floating bodies, keyed by registry spawn index (std::map: ascending,
    // deterministic iteration).
    std::map<SpawnIndex, JCFloatingBodyConfig> floating_body_configs_;

    // W8.3 water contact presentation (water_fx.hpp): the per-tick extracted
    // block (also folded into the session hash tail), the carried edge tracker
    // and the water projectile impacts recorded this tick. Presentation-only
    // value state; the native thresholds are the documented defaults.
    JcWaterFxSnapshot water_fx_;
    JcWaterFxState water_fx_state_;
    std::vector<JcWaterFxProjectileSample> water_fx_projectile_hits_;
    JcWaterFxConfig water_fx_config_{};

    // W7.5 vehicle route autopilot: the driven vehicle, the planned polyline,
    // the follower state and the trace. Independent of the player's seat (the
    // route drives while the player mans a gunner seat). Hashed at the session
    // hash tail after the mount state. `road_graph_` is borrowed content.
    JCVehicleRouteState vehicle_route_;
    const RdsFile *road_graph_ = nullptr;
    // The VM objective the auto-start last attempted (one plan attempt per
    // objective; reset on exit).
    std::optional<std::size_t> route_autostart_objective_;

    // W6 combat (combat.hpp + damageable.hpp): the borrowed weapon table, the
    // player combat state (loadout/ammo/timers/aim/RNG), the player damageable
    // core and the death/destroyed bookkeeping the snapshot reports. Value
    // state; replay-safe; the table is content, not simulation state.
    const JcWeaponTable *weapon_table_ = nullptr; // borrowed (attach_weapon_table)
    JcPlayerCombat combat_;
    JcDamageable player_damageable_{};
    bool player_dead_ = false;
    std::uint64_t player_deaths_ = 0;
    std::uint64_t destroyed_actors_ = 0;
    SpawnIndex last_destroyed_spawn_index_ = kInvalidSpawnIndex;
    std::string last_destroyed_lod_;
    std::uint64_t death_token_sequence_ = 0;
    // Fall tracking: the largest downward speed seen while airborne since the
    // last landing and whether the player was airborne.
    float fall_down_speed_ = 0.0f;
    bool was_airborne_ = false;
    // Copies of the accepted static box descriptions (insertion order =
    // capsule-world handle) so the combat trace sees the same bodies.
    std::vector<JCStaticBoxDesc> combat_static_boxes_;
    // Spawn sink entries whose decoded agent damage profile was applied.
    std::size_t last_damage_profile_entries_ = 0;

    // W6.4 agent AI runtime: one entry per managed agent (ascending spawn
    // index), the content-keyed behaviour caches, the optional decoded `.spg`
    // navigation graph and the population census. Value state; replay-safe.
    std::map<SpawnIndex, JcSessionAgent> agents_;
    std::map<std::string, std::shared_ptr<const JcFsmGraph>> fsm_cache_;
    std::map<std::string, std::shared_ptr<const JcCookedBehaviour>> bfsm_cache_;
    std::optional<JcAiGraph> agent_nav_graph_;
    std::size_t agent_over_budget_ = 0;
    std::size_t last_agent_scan_entries_ = 0;
    // World seed of the agent stream: 0 because the shipped data carries no AI
    // seed constant. The per-agent stream is a pure function of the spawn
    // index (labelled native), so identical runs reproduce it exactly.
    std::uint64_t agent_world_seed_ = 0;

    // W6.5 persistent projectiles (explosive placement, spawned projectiles,
    // impacts, the material read-out) and W6.6 death ragdolls (pure pose state
    // in ascending spawn index + optional Jolt mirror handles). Value state;
    // replay-safe; hashed at the session tail after the agent runtime.
    JcProjectileManager projectiles_;
    std::string last_impact_effect_;
    int last_impact_sound_id_ = -1;
    std::map<SpawnIndex, JcRagdollInstance> ragdolls_;
    std::map<SpawnIndex, std::uint32_t> ragdoll_physics_handles_;
    bool ragdoll_physics_enabled_ = false;

    JCDiagnostics diagnostics_;           // owned
    bool instrumentation_enabled_ = true; // W13.2 A/B switch (passive)
    // W13.2 counter-feed cursors: the last observed totals, so each step adds
    // only the delta (bodies created, voices reclaimed, ...).
    std::uint64_t last_physics_bodies_ = 0;
    std::uint64_t last_audio_reclaimed_ = 0;
    std::uint64_t state_hash_ = 0; // the most recent step's hash (0 before)

    // W5.4 sequencer (sequencer.hpp): decoded `.seq` timelines keyed by the
    // mission's authored sequence_file name (std::map: ordered lookup, no
    // hash iteration) and one fixed-step player per MissionSequencerState
    // row (row order; engaged when that row starts). Value state;
    // replay-safe; presentation-only.
    std::map<std::string, SequencerTimeline> sequences_;
    std::vector<std::optional<SequencerPlayer>> sequence_players_;
};

} // namespace just_godot
