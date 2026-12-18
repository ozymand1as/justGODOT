#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 8 part 2 (docs/next-steps.md): the NATIVE RPM/clutch engine model for
// land vehicles (M9), ported from the original project's native model
// (jcause-rework remaster src/viewer/vehicle_dynamics.{hpp,cpp} M35 +
// src/viewer/vehicle.cpp powertrain_net_torque / map_authored_clutch, per the
// docs/handoff.md decision D2 port pattern) and codified in
// docs/decoding-reference.md section 7.12 ("Native RPM/clutch model"):
//
//   rpm'      = clamp(rpm, rpm_min, rpm_max)
//   f_t       = piecewise((min, torque_at_min), (opt, 1.0), (max, torque_at_max))
//   f_r       = piecewise((min, resistance_min), (opt, resistance_opt),
//                         (max, resistance_max), clamped <= 0.95)
//   T_net     = peak_torque * f_t * (1 - f_r)
//   ratio     = primary_ratio * gear_ratio
//   wheel_rpm = forward_speed / wheel_radius * ratio * 9.5492966
//   slip      = engine_rpm - wheel_rpm
//   engagement= clamp(slip / clutch_slip_rpm, 0, 1)
//   engine_torque = abs(throttle) * T_net(engine_rpm)
//   transmitted  = engine_torque * engagement
//   axle_force   = sign(ratio) * transmitted * abs(ratio) / wheel_radius
//   omega     = engine_rpm * 0.104719755
//   engine_rpm += ((engine_torque - transmitted - 0.2*omega) / 0.5)
//                 * dt / 0.104719755
//   engine_rpm = clamp(engine_rpm, rpm_min, rpm_max)
//
// Each rear wheel receives half the axle force (section 7.12); the Jolt
// VehicleConstraint backend in JCPhysicsWorld applies that split.
//
// Pure C++20 domain code: no Godot, no Jolt, no archive, no file I/O, no
// wall clock, no map-iteration order. Every function is deterministic in its
// arguments: identical inputs produce bit-identical outputs (the float
// operations below are the documented contract; no FMA contraction choice
// may vary between runs of the same binary). The `.pfx` curve decoder
// consumes raw payload spans produced by src/physics/pfx_reader.hpp (the
// PfxObject::payload spans of the engine/transmission objects); class-name
// selection of those objects stays with the caller because section 7.4
// documents member offsets, not class names.
//
// Provenance (plan section 1.3, docs/decoding-reference.md sections 7.4/7.12):
// - DECODED: the powertrain curves (peak torque, torque/resistance fractions
//   at min/opt/max RPM, RPM min/opt/max, clutch slip RPM, primary/reverse/
//   gear ratios, shift RPMs, clutch delay) come from the authored `.pfx`
//   engine/transmission members (section 7.4 offsets); the formula chain and
//   the 9.5492966 / 0.104719755 conversions are section 7.12; the f_r <= 0.95
//   clamp is section 7.12. The torque fraction at the optimum RPM is 1.0
//   (peak torque): a labelled inference — the `.pfx` carries no opt fraction
//   (jcause-rework M35 note, carried verbatim).
// - NATIVE (Jolt defaults / policy, NOT authored): engine inertia 0.5 kg m^2
//   and damping 0.2 N m s are the Jolt VehicleEngine defaults, not decoded
//   (section 7.12: "Engine inertia 0.5 and damping 0.2 are Jolt defaults, not
//   authored"); the reverse-gear demand threshold (+/- 0.05 throttle), the
//   zero-shift-threshold fallbacks (upshift -> rpm_opt, downshift -> rpm_min)
//   and the idle initial RPM (rpm_min) are native policy ported from the
//   reference implementation; the clutch stand-in floor max(derived, 100) is
//   a labelled native stand-in — five derived clutch forms failed against
//   the original solver (section 7.12 "Jolt clutch final policy") and must
//   NOT be refit without new Havok evidence.
//
// No hidden globals: every constant is a named inline constexpr below.
// ---------------------------------------------------------------------------

// --- Constants --------------------------------------------------------------

// RPM <-> angular velocity conversions (docs/decoding-reference.md section
// 7.12). Provenance: decoded.
inline constexpr float kJCVehicleRpmToOmega = 0.104719755f; // 2*pi/60
inline constexpr float kJCVehicleOmegaToRpm = 9.5492966f;   // 60/(2*pi)

// Engine inertia (kg m^2) and damping (N m s) of the RPM update. Provenance:
// NATIVE — Jolt VehicleEngine defaults, not authored (section 7.12).
inline constexpr float kJCVehicleEngineInertia = 0.5f;
inline constexpr float kJCVehicleEngineDamping = 0.2f;

// The authored resistance fraction is clamped to this ceiling before the
// T_net = peak * f_t * (1 - f_r) reduction (section 7.12). Decoded.
inline constexpr float kJCVehicleResistanceClamp = 0.95f;

// Clutch stand-in floor: strength = max(derived, 100). Provenance: NATIVE
// stand-in (section 7.12 "Jolt clutch final policy"; five derived forms
// failed — do not refit without Havok evidence).
inline constexpr float kJCVehicleClutchStandInFloor = 100.0f;

// Reverse-gear demand selection: throttle < -threshold selects gear -1;
// throttle > +threshold while in reverse returns to gear 0. Provenance:
// NATIVE policy ported from the reference implementation (the reference uses
// +/- 0.05; section 7.12 states the demand rule without a threshold).
inline constexpr float kJCVehicleGearSelectThreshold = 0.05f;

// Gear list cap: the reference ClutchMapping carries gears[16]; the decoder
// and the step reject larger lists. NATIVE cap (port).
inline constexpr std::size_t kJCVehicleMaxGears = 16;

// --- Typed models -----------------------------------------------------------

// The authored `.pfx` powertrain curves (docs/decoding-reference.md sections
// 7.4/7.12). All floats are the authored values in their authored units:
// torques in N m, RPM in rev/min, ratios unitless, lengths in metres. The
// gear list holds the forward gear ratios in order (first element = first
// gear); reverse_ratio is the authored reverse magnitude (the step negates
// it for gear -1, falling back to gears[0] when it is zero). upshift_rpm /
// downshift_rpm are zero when the authored value is absent (the step falls
// back to rpm_opt / rpm_min — section 7.12 "Zero thresholds fall back to
// opt/min"). clutch_delay is mapped by the Jolt backend but unused by the
// native shift logic (section 7.12).
//
// torque_at_opt is deliberately NOT a field: the optimum-RPM torque fraction
// is 1.0 (peak torque), a labelled inference (see the header comment).
struct JCVehicleEngineCurves {
    float peak_torque = 0.0f;       // N m (engine @0x0C)
    float torque_at_min = 0.0f;     // fraction of peak (engine @0x10)
    float torque_at_max = 0.0f;     // fraction of peak (engine @0x14)
    float resistance_at_min = 0.0f; // loss fraction (engine @0x18)
    float resistance_at_opt = 0.0f; // loss fraction (engine @0x1C)
    float resistance_at_max = 0.0f; // loss fraction (engine @0x20)
    float rpm_min = 0.0f;           // engine @0x00
    float rpm_opt = 0.0f;           // engine @0x04 (RPM at peak torque)
    float rpm_max = 0.0f;           // engine @0x08
    float clutch_slip_rpm = 0.0f;   // engine @0x24
    float primary_ratio = 0.0f;     // transmission @0x0C
    float reverse_ratio = 0.0f;     // transmission @0x14 (authored magnitude)
    float upshift_rpm = 0.0f;       // transmission @0x08 (0 = fall back to rpm_opt)
    float downshift_rpm = 0.0f;     // transmission @0x04 (0 = fall back to rpm_min)
    float clutch_delay = 0.0f;      // transmission @0x10 (Jolt-mapped, native-unused)
    float wheel_radius = 0.0f;      // m (decoded wheel object radius, section 7.4 @0x10)
    std::array<float, kJCVehicleMaxGears> gear_ratios{}; // transmission @0x18 array
    std::uint32_t gear_count = 0;
};

// The native engine state. Provenance: NATIVE state carried as checkpoint
// state (section 7.12 / step 8: "native RPM/gear/clutch-slip/torque are
// checkpoint state"); the reference hashes exactly these fields (schema-14
// precedent). Plain POD: deterministic, trivially serializable, no hidden
// state. `current_gear` is -1 for reverse, 0 for neutral/first-demand rest
// and 0..gear_count-1 indexes gears[gear] (the reference gear indexing:
// gear g uses gears[g] clamped to the list, gear 0 uses gears[0]).
struct JCVehicleEngineState {
    float engine_rpm = 0.0f;
    float clutch_slip_rpm = 0.0f;           // engine_rpm - wheel_rpm at the clutch
    float clutch_transmitted_torque = 0.0f; // N m at the clutch, signed by ratio
    std::int32_t current_gear = 0;          // -1 reverse, >= 0 forward
};

// One engine step input. `throttle` is signed in [-1, 1] (values outside are
// clamped — labelled policy, the reference clamps driver input); negative
// selects reverse (kJCVehicleGearSelectThreshold). `forward_speed` is the
// chassis speed along its forward axis in m/s (any sign; the wheel RPM sign
// follows it). `dt` is the fixed step in seconds (> 0, finite; the world's
// fixed 1/120 s step is the caller's contract — section 7.10).
struct JCVehicleEngineInput {
    float throttle = 0.0f;
    float forward_speed = 0.0f;
    float dt = 0.0f;
};

// The quantities derived by one step (section 7.12 names). All are outputs
// of the step; nothing here feeds back except through JCVehicleEngineState.
struct JCVehicleEngineDerived {
    float f_t = 0.0f;           // torque fraction at the (clamped) RPM
    float f_r = 0.0f;           // resistance fraction, clamped <= 0.95
    float net_torque = 0.0f;    // T_net = peak * f_t * (1 - f_r), N m
    float gear_ratio = 0.0f;    // the selected gear's ratio (negative in reverse)
    float ratio = 0.0f;         // primary_ratio * gear_ratio
    float direction = 0.0f;     // sign(ratio): -1 reverse, +1 forward/neutral
    float wheel_rpm = 0.0f;     // forward_speed / wheel_radius * ratio * 9.5492966
    float slip = 0.0f;          // engine_rpm - wheel_rpm (pre-update RPM)
    float engagement = 0.0f;    // clamp(slip / clutch_slip_rpm, 0, 1)
    float engine_torque = 0.0f; // abs(throttle) * T_net, N m
    float transmitted = 0.0f;   // engine_torque * engagement, N m (unsigned)
    float axle_force = 0.0f;    // direction * transmitted * abs(ratio) / wheel_radius, N
    float omega = 0.0f;         // engine_rpm * 0.104719755, rad/s (pre-update RPM)
};

// The shift event of one step (at most one per step — section 7.12).
// Reverse-gear selection by negative throttle is demand selection, not a
// threshold shift, and never sets `shifted` (reference precedent).
struct JCVehicleEngineShift {
    bool shifted = false;
    std::int32_t from_gear = 0;
    std::int32_t to_gear = 0;
    float shift_rpm = 0.0f;     // engine RPM at the triggering step
    float threshold_rpm = 0.0f; // the authored up/downshift RPM that fired
    bool up = false;
};

// One step result: the post-update state, the derived quantities and the
// (optional) shift event.
struct JCVehicleEngineStepResult {
    JCVehicleEngineState state{};
    JCVehicleEngineDerived derived{};
    JCVehicleEngineShift shift{};
};

// --- Curve decode from `.pfx` payloads (section 7.4 offsets) -----------------

// Decodes the authored powertrain curves from the raw `.pfx` engine and
// transmission object payloads (docs/decoding-reference.md section 7.4).
// Inputs: `engine_payload` is the engine object's payload span (fixed part
// 0x28 bytes: min/opt/max RPM @0x00/04/08, peak torque @0x0C, torque at
// min/max @0x10/14, resistance min/opt/max @0x18/1C/20, clutch slip @0x24);
// `transmission_payload` is the transmission object's payload span (fixed
// part 0x30 bytes: down/up shift @0x04/08, primary ratio @0x0C, clutch delay
// @0x10, reverse @0x14, gears array header @0x18 [stale pointer, count,
// capacity], wheel torque ratios header @0x24, inline elements appended at
// the payload tail in member order — gears first, section 7.1);
// `wheel_radius` is the authored wheel radius in metres (the decoded wheel
// object's radius member, section 7.4 @0x10 — the caller reads it from the
// wheel payload; it is not an engine/transmission member); `source` labels
// errors. The wheel torque ratios array and every unknown word stay raw and
// are ignored (nothing here interprets them).
// Outputs: JCVehicleEngineCurves with the authored values verbatim
// (torque_at_opt is fixed 1.0 — labelled inference, see the header).
// Errors (malformed): a payload shorter than the fixed part, a gear count of
// zero or above kJCVehicleMaxGears, or a truncated gear element region.
// Errors (invalid_argument): any non-finite decoded float, a non-finite or
// non-positive wheel_radius. Testable purely from byte vectors. Provenance:
// decoded (the layout is established by the shipped corpus, section 7.4).
[[nodiscard]] JCResult<JCVehicleEngineCurves>
jc_pfx_decode_vehicle_engine_curves(std::span<const std::uint8_t> engine_payload,
                                    std::span<const std::uint8_t> transmission_payload,
                                    float wheel_radius, std::string_view source = "PFX");

// --- Pure engine model -------------------------------------------------------

// The resistance-net engine torque T_net (N m) at `rpm` from the authored
// piecewise curves: f_t interpolates (rpm_min, torque_at_min) -> (rpm_opt,
// 1.0) -> (rpm_max, torque_at_max), clamped to [0, 1]; f_r interpolates
// (rpm_min, resistance_min) -> (rpm_opt, resistance_opt) -> (rpm_max,
// resistance_max), clamped to [0, 0.95] (section 7.12); T_net = peak * f_t *
// (1 - f_r). `rpm` is clamped to [rpm_min, rpm_max] first (section 7.12
// "rpm' = clamp(...)"); degenerate RPM orderings are normalized
// deterministically (rpm_opt >= rpm_min, rpm_max >= rpm_opt — the reference
// mapping policy). Returns 0 for a non-finite `rpm`. noexcept. Deterministic.
// Provenance: decoded formula, native normalization (see the header).
[[nodiscard]] float jc_vehicle_engine_net_torque(const JCVehicleEngineCurves &curves,
                                                 float rpm) noexcept;

// The linear viscous clutch equivalent derived from the authored crawl point
// (jcause-rework M34, carried by section 7.12 "Jolt derived strength"):
// S_derived = T_net(min) / (clutch_slip_rpm * 2*pi/60), i.e. the net min-RPM
// torque divided by the authored slip RPM expressed in rad/s. Sheldon check
// (section 7.12): 262.5 / (2000 * 2*pi/60) = 1.253. Returns 0 for non-finite
// or non-positive inputs. noexcept. Deterministic. Provenance: decoded
// formula (the derivation arithmetic is section 7.12); the value itself is
// an input to the native stand-in below, never applied raw (the five derived
// forms failed — section 7.12).
[[nodiscard]] float jc_vehicle_clutch_strength_derived(float net_torque_at_min,
                                                       float clutch_slip_rpm) noexcept;

// The labelled NATIVE clutch stand-in (section 7.12 "Jolt clutch final
// policy"): strength = max(derived, 100). Five derived forms failed against
// the original solver (viscous stall, explicit cap overshoot, saturated
// explicit grade stall, implicit tc_next wedge stall, locked dw_next wedge
// stall); the floor stands until new Havok evidence exists — do NOT refit.
// Negative/zero inputs return the floor. noexcept. Deterministic.
// Provenance: NATIVE stand-in (labelled).
[[nodiscard]] float jc_vehicle_clutch_stand_in_strength(float derived_strength) noexcept;

// The initial engine state at idle: engine_rpm = rpm_min, gear 0, zero slip
// and transmitted torque. Provenance: NATIVE policy (the reference holds a
// constant 1000.0 default; idle-at-rpm_min is the normalized equivalent for
// authored curves with rpm_min as the idle point). Deterministic.
[[nodiscard]] JCVehicleEngineState
jc_vehicle_engine_initial_state(const JCVehicleEngineCurves &curves) noexcept;

// One deterministic engine step (section 7.12, ported from the reference
// M35 integration). Inputs: `curves` (validated below), `state` (the
// pre-step state; not mutated), `input` (throttle/forward_speed/dt).
//
// Step order (the reference order, ported verbatim):
// 1. gear demand: throttle < -kJCVehicleGearSelectThreshold selects gear -1;
//    throttle > +threshold while in reverse returns to gear 0;
// 2. one threshold shift per step: when gear >= 0 and rpm >= upshift (falling
//    back to rpm_opt when the authored threshold is zero) and a higher gear
//    exists, gear + 1; else when gear > 0 and rpm <= downshift (falling back
//    to rpm_min), gear - 1; at most one shift per step (section 7.12);
// 3. gear_ratio (reverse: -reverse_ratio, or -gears[0] when the authored
//    reverse is zero), ratio = primary * gear_ratio, direction = sign(ratio);
// 4. wheel_rpm, slip, engagement, engine_torque = abs(throttle) * T_net,
//    transmitted, axle_force, omega (the section 7.12 chain above);
// 5. RPM update + clamp to [rpm_min, rpm_max].
//
// Errors (invalid_argument): non-finite curve or input floats, rpm_min <= 0,
// peak_torque <= 0, clutch_slip_rpm <= 0, primary_ratio <= 0, wheel_radius
// <= 0, gear_count outside 1..kJCVehicleMaxGears, any gear ratio <= 0 or
// non-finite, negative reverse/upshift/downshift thresholds, dt <= 0. The
// throttle is clamped to [-1, 1] (labelled policy); non-finite throttle or
// forward_speed are rejected, never coerced.
// Outputs: JCVehicleEngineStepResult with the post-update state, the derived
// quantities and the shift event. Deterministic: identical inputs produce
// bit-identical outputs. Provenance: decoded formula chain; NATIVE inertia/
// damping (0.5/0.2 Jolt defaults), gear-select threshold, shift fallbacks
// and throttle clamp (see the header).
[[nodiscard]] JCResult<JCVehicleEngineStepResult>
jc_vehicle_engine_step(const JCVehicleEngineCurves &curves, const JCVehicleEngineState &state,
                       const JCVehicleEngineInput &input);

// The canonical state hash (reference vehicle_dynamics_hash pattern: a
// 64-bit murmur-style finalizer over the float bit patterns of engine_rpm,
// clutch_slip_rpm, clutch_transmitted_torque and current_gear, in that fixed
// order). The engine state is checkpoint state, so it is hash state too: a
// restore that loses it must diverge (reference precedent). Deterministic.
// Provenance: NATIVE hashing policy (port).
[[nodiscard]] std::uint64_t
jc_vehicle_engine_state_hash(std::uint64_t seed, const JCVehicleEngineState &state) noexcept;

} // namespace just_godot
