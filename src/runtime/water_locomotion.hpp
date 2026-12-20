#pragma once
#include "core/jc_error.hpp"
#include "physics/buoyancy.hpp"
#include "physics/capsule_controller.hpp"
#include "runtime/player_controller.hpp"

#include <array>
#include <cstdint>

namespace just_godot {

// ---------------------------------------------------------------------------
// Water locomotion — docs/playability-plan.md W4.5.
//
// Pure gameplay logic: no Godot types, no wall clock, no hidden globals, no
// allocation. The session samples the terrain under the player's feet (the
// same jc_terrain_sample_bilinear path the on-foot capsule controller uses)
// and feeds one JcWaterReading per tick; this file decides the wade/swim
// state, applies the capsule's water behaviour (buoyancy + drag + horizontal
// speed limits) and hands the player back to the plain on-foot controller
// when the feet stand on terrain above the water plane.
//
// Layering: same precedent as parachute.hpp / anim_state.hpp (W4.4/W3.3) —
// src/runtime but part of the jc_player_controller library, NOT jc_runtime
// (it consumes JCPlayerState + the capsule constants and the physics
// buoyancy math of src/physics/buoyancy.hpp; jc_runtime stays physics-free).
//
// Provenance of the CONSTANTS (the evidence vocabulary, docs
// implementation-plan.md section 1.3):
//  - DECODED (docs/decoding-reference.md sections 7.15/7.16, reused as-is
//    from src/physics/buoyancy.hpp): the sphere-cap volume/area formula
//    (jc_buoyancy_sphere_cap), F_lift = 1000*Boyancy*V*9.82
//    (jc_buoyancy_lift, water density 1000 @0xA73FB0, buoyancy gravity 9.82
//    @0xA569B4), the normal/tangent drag split with the 1e-4 skip
//    (jc_buoyancy_drag) and the integrate order (jc_integrate_linear).
//  - NATIVE (labelled; NO decoded player-swim evidence exists — the decoded
//    buoyancy model is the pfxBoyancy body path, and the player has no
//    decoded buoyancy scalars, state thresholds or swim speeds): every
//    threshold, speed limit, scalar and mass in JcWaterConfig below, the
//    wade/swim split, the surface band and the capsule-as-sphere
//    approximation (radius = capsule height / 2 centred on the capsule
//    centre). Never promote native to decoded.
//
// The water level itself is decoded: kJCTerrainWaterLevelMeters = 70
// (runtime/world_terrain.hpp); the terrain collision is byte-quantized (D1
// guest bytes), so the shore under the A1M1 landing spot samples below the
// plane (~68.4-68.9 m) — shallow water exists there.
//
// Determinism: jc_water_step is a pure function of (player state, reading,
// config, dt) plus the carried runtime counters; identical inputs produce
// bit-identical velocity/state and the canonical hash (jc_water_state_hash).
// No wall clock anywhere. Non-finite dt is REJECTED (invalid_argument,
// nothing mutates — the parachute convention); negative dt clamps to 0;
// dt is capped at kJcWaterMaxDt like the flight controller.
// ---------------------------------------------------------------------------

inline constexpr float kJcWaterMaxDt = 0.25f;       // s; the flight controller's step clamp mirror
inline constexpr float kJcWaterWadeMaxDepth = 1.0f; // m; depth < this wades, deeper swims (native)
inline constexpr float kJcWaterWadeMaxSpeed = 2.5f; // m/s horizontal limit while wading (native)
inline constexpr float kJcWaterSwimMaxSpeed = 3.0f; // m/s horizontal limit while swimming (native)
inline constexpr float kJcWaterSurfaceBand =
    0.25f; // m; feet above water + band -> out of water (native)

// The water states (native labels; the anim-side counterpart is JcAnimState::
// Swim, added additively in anim_state.hpp — no decoded animation-set
// evidence exists, decoding-reference section 3.4 deferred).
enum class JcWaterState : std::uint8_t {
    None = 0,
    Wading,
    Swimming,
};

// Stable lowercase name; out-of-range values read "unknown" (never crashes).
const char *jc_water_state_name(JcWaterState state) noexcept;

// The native water constants (labelled native; see the file comment). The
// caller may override any field (tests do). The buoyancy scalars mirror the
// pfxBoyancy field names (Boyancy @0x04, Drag @0x08, SideArea @0x0C —
// DECODED layout, decoding-reference section 7.5) but the player values are
// NATIVE fits: boyancy 0.14 makes the sphere-cap lift balance the decoded
// world gravity (kJCCapsuleGravity -22 m/s^2) at ~42 % sphere immersion,
// which floats the capsule-as-sphere with the head/torso above the plane;
// drag 30 makes the decoded drag split meaningful at swim speeds (a drag of
// 1.0 would be ~0.07 m/s^2 against an 80 kg mass); mass 80 kg is a native
// adult-mass fit (no decoded player mass exists).
struct JcWaterConfig {
    float wade_max_depth = kJcWaterWadeMaxDepth; // m; depth threshold (native)
    float wade_max_speed = kJcWaterWadeMaxSpeed; // m/s; wade horizontal limit (native)
    float swim_max_speed = kJcWaterSwimMaxSpeed; // m/s; swim horizontal limit (native)
    float surface_band = kJcWaterSurfaceBand;    // m; feet-above-water exit band (native)
    float boyancy = 0.14f;                       // pfxBoyancy Boyancy @0x04 equivalent (native)
    float drag = 30.0f;                          // pfxBoyancy Drag @0x08 equivalent (native)
    float side_area = 1.0f;                      // pfxBoyancy SideArea @0x0C equivalent (native)
    float linear_damping = 0.8f; // 1/s water linear decay (native substrate parameter)
    float mass = 80.0f;          // kg; player mass (native)
    float sphere_radius = kJCCapsuleDefaultHeight * 0.5f; // 0.9 m; capsule-as-sphere (native)
};

// One tick's water reading (the session fills it from the player state + the
// terrain sample + the effective water plane). `feet_y` is the player's feet
// reference (capsule centre - feet offset); `terrain_y` is meaningful only
// when `has_terrain` (the bilinear height under the feet, same slot the
// capsule controller samples). Non-finite components are rejected at
// jc_water_step (invalid_argument, nothing mutates).
struct JcWaterReading {
    float feet_y = 0.0f;
    bool has_terrain = false;
    float terrain_y = 0.0f;
    float water_level = 0.0f;
};

// The pure evaluation (no mutation, no forces): the state + water depth +
// submersion for one reading. Rules (native; documented so the table test can
// pin every edge):
//   1. no terrain under the feet            -> None (depth undefined).
//   2. terrain at or above the water plane  -> None (dry ground; the
//                                             exit-to-ground handback).
//   3. feet at or above water + band        -> None (clearly above the
//                                             water: jumped out / airborne).
//   4. depth = water_level - terrain_y;
//      depth < wade_max_depth               -> Wading.
//      otherwise                            -> Swimming.
// `submerged` is true when the feet are strictly below the water plane.
// Infallible pure math. Defensive gate: a non-finite component reads None
// (the step boundary rejects non-finite readings first; the gate keeps the
// pure function total — a NaN never engages a state).
struct JcWaterEvaluation {
    JcWaterState state = JcWaterState::None;
    float depth = 0.0f; // m of water at the feet location (>= 0)
    bool submerged = false;
};

[[nodiscard]] JcWaterEvaluation jc_water_evaluate(const JcWaterReading &reading,
                                                  const JcWaterConfig &config) noexcept;

// The session-carried water runtime (value type; replay-safe). `water_ticks`
// counts consecutive ticks in water and resets to 0 on any None tick, so a
// restored run that reproduces the same water engagement reproduces the
// counter. The session keeps it in an optional: engaged while the state is
// Wading/Swimming, absent when None (the flight-controller presence pattern).
struct JcWaterRuntimeState {
    JcWaterState state = JcWaterState::None;
    float depth = 0.0f; // m at the feet location
    bool submerged = false;
    std::uint64_t water_ticks = 0;
};

[[nodiscard]] bool jc_water_runtime_equal(const JcWaterRuntimeState &a,
                                          const JcWaterRuntimeState &b) noexcept;

// Canonical 64-bit FNV-1a over the runtime state in fixed field order (state
// byte, depth IEEE-754 bits, submerged byte, ticks) — the same encoding rule
// as every other seam. The session feeds presence + this hash at the END of
// the canonical session hash (after the flight fields), so the field order
// stays stable without water.
[[nodiscard]] std::uint64_t jc_water_state_hash(const JcWaterRuntimeState &state) noexcept;

// One tick outcome (the flight controller's step-result analogue). `clamped`
// reports a horizontal speed clamp this tick; `lift` is the buoyancy lift in
// newtons (the decoded jc_buoyancy_lift output); `hash` is a canonical FNV-1a
// over the output fields in fixed order (state, depth bits, submerged,
// clamped, lift bits) — identical inputs give identical hashes.
struct JcWaterStepResult {
    JcWaterState state = JcWaterState::None;
    float depth = 0.0f;
    bool submerged = false;
    bool clamped = false;
    float lift = 0.0f;
    std::uint64_t hash = 0;
};

// Advances ONE water tick on top of the already-stepped on-foot player state
// (the session runs the capsule controller FIRST, then this):
//  - evaluates the state from the reading (the rules above);
//  - None: no forces, the runtime resets (water_ticks = 0) — the session
//    then hands the player back to the plain on-foot controller;
//  - Wading/Swimming: the capsule-as-sphere buoyancy + drag path runs
//    (DECODED formulas from src/physics/buoyancy.hpp: sphere cap on the
//    capsule centre at config.sphere_radius, lift = 1000*boyancy*V*9.82,
//    normal/tangent drag against the vertical axis, then the decoded
//    integrate order v += inv_mass*dt*F; v += dt*gravity; v *= max(0,
//    1-rate*dt) — this step supplies NO gravity of its own (the capsule
//    controller already applied it this tick; gravity here is the zero
//    vector) and the water linear damping; the horizontal speed is then
//    clamped to the state's limit (native table).
// The player position is NOT integrated here (the capsule controller owns
// position; the modified velocity takes effect on the next tick). The
// runtime carries state/depth/submerged and advances water_ticks.
// Errors (invalid_argument; a rejected step mutates nothing): any non-finite
// component of the player state, a non-finite reading component, or a
// non-finite dt. Negative dt clamps to 0; dt is capped at kJcWaterMaxDt.
// No clock, no allocation, no I/O. Deterministic.
[[nodiscard]] JCResult<JcWaterStepResult>
jc_water_step(JCPlayerState &player, JcWaterRuntimeState &runtime, const JcWaterReading &reading,
              const JcWaterConfig &config, float dt) noexcept;

} // namespace just_godot
