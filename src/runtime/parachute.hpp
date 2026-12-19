#pragma once
#include "core/jc_error.hpp"
#include "runtime/player_controller.hpp"

#include <array>
#include <cstdint>

namespace just_godot {

// ---------------------------------------------------------------------------
// Freefall + parachute flight controller — docs/playability-plan.md W4.4.
//
// PORT of the jcause remaster's N11.0 native controller
// (jcause/remaster/src/viewer/parachute.hpp + .cpp, the pure-CPU flight
// controller gated by jc2026_parachute_tests). Pure gameplay logic: no Godot
// types, no wall clock, no hidden globals, no allocation. It consumes the
// session's deterministic capsule collision world (terrain heightfield
// sampling through jc_terrain_sample_bilinear, the same path the on-foot
// capsule controller uses) and produces the deterministic
// freefall -> deploy -> canopy glide -> landing state.
//
// Layering: this file lives in src/runtime but belongs to the
// jc_player_controller library, NOT jc_runtime — the same precedent as
// anim_state.hpp (W3.3): it consumes JCPlayerState/JCInputFrame and the
// capsule constants of capsule_controller.hpp, and jc_runtime must stay
// physics-free. jc_game (the session) links it transitively.
//
// Provenance of the CONSTANTS (jcause docs/jc2026-remaster.md N11.0 status,
// ~line 5519, and the remaster's own parachute.hpp defaults — the values the
// code says, cited per field): gravity 9.81 m/s^2, terminal 29 m/s (linear
// drag), freefall steering 28 m/s, freefall accel 24 m/s^2, auto-deploy
// altitude 380 m AGL (the remaster default; the earlier `--parachute-deploy-
// altitude` default was 150 m AGL — N11.0's before/after table moved it to
// 380 m per N9.41), deploy 0.70 s, canopy descent 11 m/s (brake 5.5), canopy
// forward 19 m/s (brake 6), side 8 m/s, canopy accel 10 m/s^2, landing pose
// 0.833 s (the shipped land_chute.anim duration), guidance freefall 30 m/s /
// guidance canopy 19.5 m/s. ALL labelled NATIVE fits — not decoded Havok or
// original-controller code; the remaster fitted them to the decoded A1M1
// start teleport and the original frame-4230 oracle camera. The decoded
// facts of this port are the teleport (15920.541, 929.603, -13804.529) and
// the `m1_land_point` (14695.2646, 71.3822, -13800.5420) the caller may
// supply as the landing target; never promote native to decoded.
//
// Adaptations where JCCapsuleCollisionWorld differs from the remaster's
// CollisionWorld (documented, per the W4.4 brief):
//  - Support = terrain heightfield + water only. The remaster's static-proxy
//    tops (collision_support) and dynamic vehicle OBBs are NOT ported: the
//    local capsule API exposes no box-top query without an API change (out
//    of this step's scope), so flight contact is terrain + water and
//    `wall_contacts`/`landed_on_vehicle` stay inert. The on-foot capsule
//    controller keeps its own box path.
//  - Position convention: JCPlayerState.position is the capsule CENTRE (the
//    session convention); the remaster works in feet space. Every support/
//    altitude/landing computation here converts to the feet reference
//    (centre - feet_offset, feet_offset from the config capsule dimensions)
//    and converts back, so the remaster's math is preserved exactly.
//  - Look: JCPlayerState carries no yaw/pitch, so the flight state owns them;
//    the frame's quantized look axes decode to [-1, 1] (a/127.0f) and scale
//    by the native per-tick knob below (labelled native — no decoded
//    look-scale exists yet).
//  - dt: non-finite dt is REJECTED (invalid_argument, nothing mutates — the
//    capsule-controller contract; the remaster clamps it to 0). Negative dt
//    clamps to 0 like the remaster; dt is capped at 0.25 s like the remaster.
//
// Determinism: fixed-tick step (the session feeds dt = 1/120 s); identical
// inputs -> bit-identical state and canonical hash (jc_flight_state_hash).
// No wall clock anywhere.
// ---------------------------------------------------------------------------

inline constexpr float kJcFlightMaxPitch = 1.45f;     // rad; the remaster's kMaxPitch mirror
inline constexpr float kJcFlightMaxDt = 0.25f;        // s; the remaster's step clamp
inline constexpr float kJcFlightLookPerUnit = 0.02f;  // rad per decoded look unit per tick (native)
inline constexpr float kJcFlightLandingTouch = 0.15f; // m; the remaster's support touch tolerance

// The flight phases (the remaster's FlightPhase, dense 0..4; the HUD strings
// the W4.4 panel reads: freefall/gliding/landing).
enum class JcFlightPhase : std::uint8_t {
    Grounded = 0,
    Freefall = 1,
    Deploying = 2,
    Gliding = 3,
    Landing = 4,
};

// Stable lowercase name; out-of-range values read "ground" (never crashes).
const char *jc_flight_phase_name(JcFlightPhase phase) noexcept;

// The native flight constants (jcause N11.0; every default is the value the
// remaster's parachute.hpp code says — cited in the file comment above).
// Labelled native fits; the caller may override any field (tests do).
struct JcFlightConfig {
    float gravity = 9.81f;                 // m/s^2 (N11.0 after-table; was 22 pre-fit)
    float terminal_speed = 29.0f;          // m/s linear-drag terminal (was 55 clamp pre-fit)
    float freefall_steer_speed = 28.0f;    // m/s (was 18 pre-fit)
    float freefall_accel = 24.0f;          // m/s^2 steering approach rate
    float auto_deploy_altitude = 380.0f;   // m AGL trigger (remaster default; 150 was pre-fit)
    float deploy_seconds = 0.70f;          // s; chute_unfolding pacing
    float canopy_descent = 11.0f;          // m/s (was 7.5 pre-fit)
    float canopy_brake_descent = 5.5f;     // m/s (was 3.5 pre-fit)
    float canopy_forward = 19.0f;          // m/s (was 14 pre-fit)
    float canopy_side = 8.0f;              // m/s (config parity; steering scales through steer)
    float canopy_brake_forward = 6.0f;     // m/s (was 4 pre-fit)
    float canopy_accel = 10.0f;            // m/s^2
    float landing_seconds = 0.833f;        // s; the shipped land_chute.anim duration
    float guidance_freefall_speed = 30.0f; // m/s; decoded-target guidance (native)
    float guidance_canopy_forward = 19.5f; // m/s; decoded-target guidance (native)
    float capsule_radius = kJCCapsuleDefaultRadius; // 0.35 m (decoded)
    float capsule_height = kJCCapsuleDefaultHeight; // 1.8 m (decoded)
};

// The flight world: the borrowed collision surface, the water plane and the
// optional decoded landing target. The collision pointer is borrowed and must
// outlive the flight (the session owns both). `has_landing_target` + the
// target position engage the guidance law ONLY while the caller supplies
// them — the remaster rule; the start-over-water gate (terrain height under
// the start below the water level) is the session's policy when it supplies
// the target (game_session.cpp). Non-finite water/target components are
// rejected at step() (invalid_argument, nothing mutates).
struct JcFlightWorld {
    const JCCapsuleCollisionWorld *collision = nullptr; // terrain sampling; boxes inert here
    bool has_water = false;
    float water_level = 0.0f; // m (kJCTerrainWaterLevelMeters when terrain-attached)
    bool has_landing_target = false;
    std::array<float, 3> landing_target{}; // scene space (A1M1 `m1_land_point`)
};

// The flight state (value type; replay-safe). `yaw`/`pitch` are flight-owned
// look state (JCPlayerState carries none). `landing_position` is the feet
// reference of the landing contact. Counters are deterministic (no clock).
struct JcFlightState {
    JcFlightPhase phase = JcFlightPhase::Grounded;
    bool auto_deploy = true;
    bool canopy_deployed = false;
    bool landed = false;
    bool landed_on_water = false;

    float yaw = 0.0f;   // rad; forward = (sin yaw, 0, cos yaw)
    float pitch = 0.0f; // rad; clamped to +/- kJcFlightMaxPitch
    float phase_time = 0.0f;
    float air_time = 0.0f;
    float canopy_open = 0.0f;  // 0..1 visual opening
    float altitude_agl = 0.0f; // m above the highest support (HUD ALT)
    float deploy_altitude = 0.0f;
    float freefall_seconds = 0.0f;
    float glide_seconds = 0.0f;

    // Last input classification (clip selection on the Godot side).
    int turn = 0; // -1 left, +1 right, 0
    bool braking = false;
    bool guided = false; // last step steered toward the decoded target

    std::array<float, 3> landing_position{}; // feet reference of the contact

    std::uint64_t wall_contacts = 0; // inert: no static-proxy path (see file comment)
    std::uint64_t ground_contacts = 0;
    std::uint64_t steps = 0;
};

// One tick outcome (the remaster's FlightStepResult, minus the vehicle fields
// the unported dynamic-box path would fill).
struct JcFlightStepResult {
    bool landed = false;
    bool on_water = false;
    bool wall_contact = false; // inert (no static-proxy path)
    bool guided = false;
    float altitude_agl = 0.0f;
    std::array<float, 3> landing_position{}; // feet reference
};

[[nodiscard]] bool jc_flight_state_equal(const JcFlightState &a, const JcFlightState &b) noexcept;

// Starts a freefall: `center` is the capsule CENTRE in scene space (the
// JCPlayerState convention; the session converts a feet teleport point with
// the player's feet offset before calling). Velocity is cleared, grounded is
// false, and the flight state resets (yaw/pitch included — a new flight starts
// level). `auto_deploy` selects the AGL trigger. Mirrors the remaster's
// start_freefall.
void jc_flight_start_freefall(JCPlayerState &player, JcFlightState &state,
                              const std::array<float, 3> &center, bool auto_deploy) noexcept;

// Manual deploy request (the E bit, kJCInputActionUse). Returns false unless
// the state is in freefall (the remaster's one-shot rule); true flips to
// Deploying and records the deploy altitude.
bool jc_flight_deploy(JcFlightState &state) noexcept;

// Advances freefall/deploy/glide/landing by `dt` (capped at kJcFlightMaxDt).
// When the landing timer expires the phase becomes Grounded; the caller
// (the session) then resumes the on-foot controller on the next tick. The
// player state is updated in place (position centre / velocity / grounded).
// Errors (invalid_argument): any non-finite component of the player state,
// a non-finite dt, or a non-finite water/target component; a rejected step
// mutates nothing. No clock, allocation or I/O.
[[nodiscard]] JCResult<JcFlightStepResult>
jc_flight_step(JCPlayerState &player, JcFlightState &state, const JCInputFrame &input,
               const JcFlightWorld &world, const JcFlightConfig &config, float dt) noexcept;

// Canonical 64-bit FNV-1a over the flight state in fixed field order (the
// same encoding rule as every other seam). The session feeds this into the
// canonical hash while a flight is active, so a restored run that reproduces
// the same flight reproduces the same hash.
[[nodiscard]] std::uint64_t jc_flight_state_hash(const JcFlightState &state) noexcept;

} // namespace just_godot
