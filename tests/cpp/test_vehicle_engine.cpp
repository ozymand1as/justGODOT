// Step 8 part 2 vehicle tests (docs/next-steps.md step 8; docs/decoding-
// reference.md sections 7.4/7.12; docs/handoff.md decision D2 port pattern):
// synthetic `.pfx` payload bytes and synthetic scenes only — no original
// assets, no Godot, no wall clock. The real-vehicle gate stays deferred (it
// needs the corpus `.pfx` vehicle entry selection, which is not pinned yet);
// every core gate below runs headless and self-contained in CI.
//
// Gates:
// - the native RPM/clutch engine model is deterministic: identical inputs
//   -> bit-identical state + derived quantities + canonical hash;
// - f_r clamps at <= 0.95 (a resistance_max above the ceiling behaves
//   exactly like one at it);
// - T_net = peak * f_t * (1 - f_r) holds, including the section 7.12
//   Sheldon launch arithmetic (T_net(min) = 262.5 Nm, engagement 0.5,
//   axle force ~7153 N);
// - negative throttle selects reverse gear -1 (demand selection, no shift
//   event); positive after reverse returns to gear 0;
// - one shift per step (up at >= upshift, down at <= downshift when
//   gear > 0, zero thresholds fall back to opt/min, no shift past the top
//   gear);
// - RPM clamps to the authored [rpm_min, rpm_max] range;
// - the labelled clutch stand-in strength = max(derived, 100) is applied
//   (the M34 derived value 1.253 for the Sheldon crawl point floors to 100);
// - the `.pfx` curve decoder reads the section 7.4 member offsets from
//   synthetic payloads and rejects malformed/invalid bytes structurally;
// - the Jolt VehicleConstraint backend: the chassis rests on the static
//   ground with four grounded wheels, the native axle force drives it,
//   the steering sign is negated at the Jolt call site, a nonzero input
//   wakes a sleeping chassis, the clutch stand-in readback matches the
//   policy, and identical builds are bit-exact (canonical hash gate).

#include "physics/jc_physics_world.hpp"
#include "physics/stable_order.hpp"
#include "physics/vehicle_engine.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <tuple>
#include <vector>

using Catch::Approx;
using namespace just_godot;

namespace {

// --- Synthetic curve fixtures (the section 7.12 authored table, used as
// synthetic test data; no original asset is read) ---------------------------

// The Sheldon `lave_006_sheldon` powertrain row (section 7.12): peak 700 Nm,
// torque min/max 0.5/0.5, resistance 0.25/0.35/1.0, slip 2000, RPM
// 1000/4800/9000, primary 8.236, gears 3.375/2.25/1.5/1.3, down/up
// 3200/7000, wheel r 0.51. The reverse ratio is not in the table; the
// fixtures set it explicitly where reverse matters.
JCVehicleEngineCurves sheldon_curves() {
    JCVehicleEngineCurves curves{};
    curves.peak_torque = 700.0f;
    curves.torque_at_min = 0.5f;
    curves.torque_at_max = 0.5f;
    curves.resistance_at_min = 0.25f;
    curves.resistance_at_opt = 0.35f;
    curves.resistance_at_max = 1.0f;
    curves.rpm_min = 1000.0f;
    curves.rpm_opt = 4800.0f;
    curves.rpm_max = 9000.0f;
    curves.clutch_slip_rpm = 2000.0f;
    curves.primary_ratio = 8.236f;
    curves.reverse_ratio = 3.375f;
    curves.upshift_rpm = 7000.0f;
    curves.downshift_rpm = 3200.0f;
    curves.clutch_delay = 0.1f;
    curves.wheel_radius = 0.51f;
    const float gears[] = {3.375f, 2.25f, 1.5f, 1.3f};
    for (std::size_t i = 0; i < 4; ++i)
        curves.gear_ratios[i] = gears[i];
    curves.gear_count = 4;
    return curves;
}

// A small flat four-wheeler scene for the Jolt backend gates: a static
// ground box (top face at y = 0), a 1200 kg dynamic box chassis (the
// section 7.12 vehicle default mass) and four wheels on the lave_028-style
// hardpoints. The engine is the Sheldon powertrain (synthetic).
JCPhysicsVehicleDesc vehicle_desc(JCPhysicsVehicleDriveMode mode) {
    JCPhysicsVehicleDesc desc{};
    desc.chassis.shape = JCPhysicsShapeKind::box;
    desc.chassis.motion = JCPhysicsMotionKind::dynamic;
    desc.chassis.box_half_extents = {1.0f, 0.4f, 2.0f};
    desc.chassis.position = {0.0f, 1.0f, 0.0f};
    desc.chassis.mass = 1200.0f;
    desc.chassis.stable_ordinal = jc_stable_ordinal(JCPhysicsBodyClass::vehicle, 0).value();
    desc.drive_mode = mode;
    // Wheels 0/1 front steerable, 2/3 rear driven (the reference layout).
    const std::array<float, 3> positions[4] = {
        {0.8f, -0.3f, 1.2f}, {-0.8f, -0.3f, 1.2f}, {0.8f, -0.3f, -1.2f}, {-0.8f, -0.3f, -1.2f}};
    for (std::size_t i = 0; i < 4; ++i) {
        JCPhysicsVehicleWheelDesc &wheel = desc.wheels[i];
        wheel.position = positions[i];
        wheel.radius = 0.51f;
        wheel.width = 0.4f;
        wheel.suspension_min_length = 0.04f;
        wheel.suspension_max_length = 0.5f;
        wheel.suspension_strength_kn_per_m = 30.0f; // the lave_028 authored 30 kN/m
        wheel.suspension_damping_kn_s_per_m = 9.0f; // the lave_028 authored 9 kN·s/m
        wheel.steerable = i < 2;
        wheel.driven = i >= 2;
        wheel.handbrake = i >= 2;
        wheel.brake_torque = 1500.0f;
        wheel.handbrake_torque = 1500.0f;
        wheel.tire_friction = 0.55f; // the lave_028 authored friction
        wheel.wheel_mass = 20.0f;
    }
    JCPhysicsVehicleEngineDesc &engine = desc.engine;
    const JCVehicleEngineCurves curves = sheldon_curves();
    engine.peak_torque = curves.peak_torque;
    engine.torque_at_min = curves.torque_at_min;
    engine.torque_at_max = curves.torque_at_max;
    engine.resistance_at_min = curves.resistance_at_min;
    engine.resistance_at_opt = curves.resistance_at_opt;
    engine.resistance_at_max = curves.resistance_at_max;
    engine.rpm_min = curves.rpm_min;
    engine.rpm_opt = curves.rpm_opt;
    engine.rpm_max = curves.rpm_max;
    engine.clutch_slip_rpm = curves.clutch_slip_rpm;
    engine.primary_ratio = curves.primary_ratio;
    engine.reverse_ratio = curves.reverse_ratio;
    engine.upshift_rpm = curves.upshift_rpm;
    engine.downshift_rpm = curves.downshift_rpm;
    engine.clutch_delay = curves.clutch_delay;
    engine.gear_ratios = curves.gear_ratios;
    engine.gear_count = curves.gear_count;
    return desc;
}

// Adds one static ground box (top face at y = 0) and returns its body
// handle. Synthetic scene fixture only.
std::uint32_t add_ground(JCPhysicsWorld &world) {
    JCPhysicsBodyDesc ground{};
    ground.shape = JCPhysicsShapeKind::box;
    ground.motion = JCPhysicsMotionKind::static_;
    ground.box_half_extents = {256.0f, 0.5f, 256.0f};
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.friction = 0.8f;
    ground.stable_ordinal = jc_stable_ordinal(JCPhysicsBodyClass::static_, 0).value();
    const JCResult<std::uint32_t> handle = world.add_body(ground);
    REQUIRE(handle.has_value());
    return handle.value();
}

// Bit-exact float compare (the determinism gate: same bits, not approx).
bool same_floats(const float *a, const float *b, std::size_t count) {
    return std::memcmp(a, b, count * sizeof(float)) == 0;
}

// --- Synthetic `.pfx` payload builders (section 7.4 member offsets) ---------

void push_f32(std::vector<std::uint8_t> &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    for (std::size_t i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFFu));
}

void push_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu));
}

// The synthetic Sheldon engine payload (section 7.4: 0x28 fixed part).
std::vector<std::uint8_t> sheldon_engine_payload() {
    std::vector<std::uint8_t> out;
    push_f32(out, 1000.0f); // 0x00 rpm_min
    push_f32(out, 4800.0f); // 0x04 rpm_opt
    push_f32(out, 9000.0f); // 0x08 rpm_max
    push_f32(out, 700.0f);  // 0x0C peak torque
    push_f32(out, 0.5f);    // 0x10 torque at min
    push_f32(out, 0.5f);    // 0x14 torque at max
    push_f32(out, 0.25f);   // 0x18 resistance min
    push_f32(out, 0.35f);   // 0x1C resistance opt
    push_f32(out, 1.0f);    // 0x20 resistance max
    push_f32(out, 2000.0f); // 0x24 clutch slip
    return out;
}

// The synthetic Sheldon transmission payload (section 7.4: 0x30 fixed part
// + the inline gears tail; the 0x00 word and the wheel-torque-ratios header
// stay raw).
std::vector<std::uint8_t> sheldon_transmission_payload() {
    std::vector<std::uint8_t> out;
    push_u32(out, 0x1234u); // 0x00 unknown word (stays raw)
    push_f32(out, 3200.0f); // 0x04 downshift
    push_f32(out, 7000.0f); // 0x08 upshift
    push_f32(out, 8.236f);  // 0x0C primary ratio
    push_f32(out, 0.1f);    // 0x10 clutch delay
    push_f32(out, 3.375f);  // 0x14 reverse
    push_u32(out, 0xABCDu); // 0x18 gears array: stale pointer (raw)
    push_u32(out, 4u);      // 0x1C gears count
    push_u32(out, 4u);      // 0x20 gears capacity (raw)
    push_u32(out, 0u);      // 0x24 wheel torque ratios: stale (raw)
    push_u32(out, 0u);      // 0x28 wheel torque ratios: count (raw)
    push_u32(out, 0u);      // 0x2C wheel torque ratios: capacity (raw)
    push_f32(out, 3.375f);  // 0x30 gears[0]
    push_f32(out, 2.25f);   // gears[1]
    push_f32(out, 1.5f);    // gears[2]
    push_f32(out, 1.3f);    // gears[3]
    return out;
}

} // namespace

// ===========================================================================
// The native RPM/clutch engine model (section 7.12)
// ===========================================================================

TEST_CASE("vehicle engine: Sheldon launch reproduces the section 7.12 arithmetic") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    REQUIRE(state.engine_rpm == 1000.0f);
    REQUIRE(state.current_gear == 0);

    const JCVehicleEngineInput input{1.0f, 0.0f, 1.0f / 120.0f};
    const JCResult<JCVehicleEngineStepResult> result = jc_vehicle_engine_step(curves, state, input);
    REQUIRE(result.has_value());
    const JCVehicleEngineStepResult &step = result.value();

    // T_net(min) = 700 * 0.5 * (1 - 0.25) = 262.5 Nm (exact in binary).
    CHECK(step.derived.net_torque == 262.5f);
    CHECK(step.derived.f_t == 0.5f);
    CHECK(step.derived.f_r == 0.25f);
    // Wheel stationary: wheel_rpm = 0, slip = engine rpm, engagement 1000/2000.
    CHECK(step.derived.wheel_rpm == 0.0f);
    CHECK(step.derived.slip == 1000.0f);
    CHECK(step.derived.engagement == 0.5f);
    // transmitted = 262.5 * 0.5 = 131.25 Nm; axle force with the total ratio
    // 8.236 * 3.375 over the 0.51 m wheel: the section 7.12 Sheldon launch
    // value ~7153 N (the doc's 7153.3 carries its own rounding).
    CHECK(step.derived.transmitted == 131.25f);
    CHECK(step.derived.axle_force == Approx(7153.4f).margin(1.0f));
    CHECK(step.derived.ratio == Approx(27.7965f).margin(0.001f));
    CHECK(step.derived.direction == 1.0f);
    CHECK(step.derived.omega == Approx(1000.0f * kJCVehicleRpmToOmega));
    // The RPM update: (262.5 - 131.25 - 0.2 * omega) / 0.5 * dt / 0.1047...
    const float omega = 1000.0f * kJCVehicleRpmToOmega;
    const float expected_rpm = 1000.0f + ((262.5f - 131.25f - 0.2f * omega) / 0.5f) *
                                             (1.0f / 120.0f) / kJCVehicleRpmToOmega;
    CHECK(step.state.engine_rpm == Approx(expected_rpm).margin(0.001f));
    CHECK(step.state.clutch_slip_rpm == 1000.0f);
    CHECK(step.state.clutch_transmitted_torque == 131.25f);
    CHECK_FALSE(step.shift.shifted);
}

TEST_CASE("vehicle engine: T_net = peak * f_t * (1 - f_r) holds across the curve") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    // At the optimum RPM the torque fraction is 1.0 (the labelled inference:
    // the `.pfx` carries no opt fraction): T_net(opt) = 700 * (1 - 0.35).
    CHECK(jc_vehicle_engine_net_torque(curves, 4800.0f) == Approx(700.0f * 0.65f).margin(0.001f));
    // At rpm_min: 700 * 0.5 * (1 - 0.25) = 262.5.
    CHECK(jc_vehicle_engine_net_torque(curves, 1000.0f) == Approx(262.5f).margin(0.0001f));
    // At rpm_max the resistance clamps at 0.95: 700 * 0.5 * 0.05.
    CHECK(jc_vehicle_engine_net_torque(curves, 9000.0f) ==
          Approx(700.0f * 0.5f * 0.05f).margin(0.001f));
    // Out-of-range RPM clamps into the authored range (section 7.12 rpm').
    CHECK(jc_vehicle_engine_net_torque(curves, -500.0f) ==
          jc_vehicle_engine_net_torque(curves, 1000.0f));
    CHECK(jc_vehicle_engine_net_torque(curves, 50000.0f) ==
          jc_vehicle_engine_net_torque(curves, 9000.0f));
    // Non-finite RPM yields 0, never NaN.
    CHECK(jc_vehicle_engine_net_torque(curves, NAN) == 0.0f);
}

TEST_CASE("vehicle engine: f_r clamps at <= 0.95") {
    JCVehicleEngineCurves curves = sheldon_curves();
    const float at_ceiling = jc_vehicle_engine_net_torque(curves, 9000.0f);
    // A resistance above the ceiling behaves exactly like one at it.
    curves.resistance_at_max = 2.0f;
    curves.resistance_at_opt = 1.9f;
    CHECK(jc_vehicle_engine_net_torque(curves, 9000.0f) == at_ceiling);
    CHECK(jc_vehicle_engine_net_torque(curves, 4800.0f) ==
          Approx(700.0f * 1.0f * (1.0f - 0.95f)).margin(0.001f));
    // The clamp also shows in the derived f_r of a step.
    const JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    const JCVehicleEngineInput input{1.0f, 0.0f, 1.0f / 120.0f};
    const JCResult<JCVehicleEngineStepResult> result = jc_vehicle_engine_step(curves, state, input);
    REQUIRE(result.has_value());
    CHECK(result.value().derived.f_r <= kJCVehicleResistanceClamp);
}

TEST_CASE("vehicle engine: negative throttle selects reverse gear -1") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);

    // Demand selection, not a threshold shift: no shift event, gear -1.
    const JCResult<JCVehicleEngineStepResult> reverse =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{-1.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(reverse.has_value());
    CHECK(reverse.value().state.current_gear == -1);
    CHECK_FALSE(reverse.value().shift.shifted);
    // Reverse ratio negates the direction: the axle force opposes forward.
    CHECK(reverse.value().derived.direction == -1.0f);
    CHECK(reverse.value().derived.gear_ratio == Approx(-3.375f));
    CHECK(reverse.value().derived.axle_force < 0.0f);

    // Positive after reverse returns to gear 0 (neutral), again no shift event.
    const JCResult<JCVehicleEngineStepResult> forward = jc_vehicle_engine_step(
        curves, reverse.value().state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(forward.has_value());
    CHECK(forward.value().state.current_gear == 0);
    CHECK_FALSE(forward.value().shift.shifted);
    CHECK(forward.value().derived.direction == 1.0f);

    // A tiny negative throttle (below the +/- 0.05 demand threshold) does
    // NOT select reverse (the ported reference threshold).
    const JCResult<JCVehicleEngineStepResult> tiny =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{-0.02f, 0.0f, 1.0f / 120.0f});
    REQUIRE(tiny.has_value());
    CHECK(tiny.value().state.current_gear == 0);
}

TEST_CASE("vehicle engine: one shift per step, thresholds and fallbacks") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    state.engine_rpm = 8000.0f; // above the 7000 upshift threshold

    // Upshift by exactly one gear per step, even though 8000 stays above the
    // threshold (section 7.12: one shift per step).
    for (std::int32_t expected = 1; expected <= 3; ++expected) {
        const JCResult<JCVehicleEngineStepResult> result =
            jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
        REQUIRE(result.has_value());
        CHECK(result.value().state.current_gear == expected);
        CHECK(result.value().shift.shifted);
        CHECK(result.value().shift.up);
        CHECK(result.value().shift.from_gear == expected - 1);
        CHECK(result.value().shift.to_gear == expected);
        CHECK(result.value().shift.threshold_rpm == 7000.0f);
        state = result.value().state;
        // Keep the RPM pinned above the threshold (the throttle is 0 here,
        // so re-pin explicitly to isolate the shift ladder).
        state.engine_rpm = 8000.0f;
    }
    // No shift past the top gear (3 = gear_count - 1).
    const JCResult<JCVehicleEngineStepResult> top =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(top.has_value());
    CHECK_FALSE(top.value().shift.shifted);
    CHECK(top.value().state.current_gear == 3);

    // Downshift: gear 3, RPM at/below the 3200 downshift threshold.
    state.engine_rpm = 3000.0f;
    state.current_gear = 3;
    const JCResult<JCVehicleEngineStepResult> down =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(down.has_value());
    CHECK(down.value().state.current_gear == 2);
    CHECK(down.value().shift.shifted);
    CHECK_FALSE(down.value().shift.up);
    CHECK(down.value().shift.threshold_rpm == 3200.0f);

    // Zero authored thresholds fall back to rpm_opt (up) / rpm_min (down).
    JCVehicleEngineCurves fallback = sheldon_curves();
    fallback.upshift_rpm = 0.0f;
    fallback.downshift_rpm = 0.0f;
    JCVehicleEngineState up_state = jc_vehicle_engine_initial_state(fallback);
    up_state.engine_rpm = 5000.0f; // >= rpm_opt 4800
    const JCResult<JCVehicleEngineStepResult> up_fallback =
        jc_vehicle_engine_step(fallback, up_state, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(up_fallback.has_value());
    CHECK(up_fallback.value().state.current_gear == 1);
    CHECK(up_fallback.value().shift.threshold_rpm == 4800.0f);
    JCVehicleEngineState down_state = jc_vehicle_engine_initial_state(fallback);
    down_state.engine_rpm = 1000.0f; // <= rpm_min
    down_state.current_gear = 2;
    const JCResult<JCVehicleEngineStepResult> down_fallback = jc_vehicle_engine_step(
        fallback, down_state, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(down_fallback.has_value());
    CHECK(down_fallback.value().state.current_gear == 1);
    CHECK(down_fallback.value().shift.threshold_rpm == 1000.0f);
}

TEST_CASE("vehicle engine: RPM clamps to the authored range") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    // Full throttle from rest for 20 s of fixed steps: the RPM rises but
    // never exceeds rpm_max (the clamp is the gate, not the equilibrium).
    for (int i = 0; i < 2400; ++i) {
        const JCResult<JCVehicleEngineStepResult> result =
            jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f});
        REQUIRE(result.has_value());
        state = result.value().state;
        CHECK(state.engine_rpm <= curves.rpm_max);
        CHECK(state.engine_rpm >= curves.rpm_min);
    }
    CHECK(state.engine_rpm > curves.rpm_min); // it moved off idle
    // Zero throttle at rest: damping drags the RPM down to the floor.
    JCVehicleEngineState revved = jc_vehicle_engine_initial_state(curves);
    revved.engine_rpm = 9000.0f;
    for (int i = 0; i < 2400; ++i) {
        const JCResult<JCVehicleEngineStepResult> result =
            jc_vehicle_engine_step(curves, revved, JCVehicleEngineInput{0.0f, 0.0f, 1.0f / 120.0f});
        REQUIRE(result.has_value());
        revved = result.value().state;
    }
    CHECK(revved.engine_rpm == curves.rpm_min);
}

TEST_CASE("vehicle engine: the clutch stand-in strength = max(derived, 100)") {
    // The M34 crawl-point derivation (section 7.12): Sheldon T_net(min)
    // 262.5 Nm over the 2000 RPM slip in rad/s = 1.253.
    const float derived = jc_vehicle_clutch_strength_derived(262.5f, 2000.0f);
    CHECK(derived == Approx(1.2533f).margin(0.001f));
    // The labelled native stand-in floors it at 100 (five derived forms
    // failed; do NOT refit without Havok evidence).
    CHECK(jc_vehicle_clutch_stand_in_strength(derived) == kJCVehicleClutchStandInFloor);
    CHECK(jc_vehicle_clutch_stand_in_strength(150.0f) == 150.0f);
    CHECK(jc_vehicle_clutch_stand_in_strength(0.0f) == kJCVehicleClutchStandInFloor);
    CHECK(jc_vehicle_clutch_stand_in_strength(-5.0f) == kJCVehicleClutchStandInFloor);
    CHECK(jc_vehicle_clutch_stand_in_strength(NAN) == kJCVehicleClutchStandInFloor);
    // The derived value itself is 0 for degenerate inputs (never NaN).
    CHECK(jc_vehicle_clutch_strength_derived(0.0f, 2000.0f) == 0.0f);
    CHECK(jc_vehicle_clutch_strength_derived(262.5f, 0.0f) == 0.0f);
    CHECK(jc_vehicle_clutch_strength_derived(NAN, 2000.0f) == 0.0f);
}

TEST_CASE("vehicle engine: determinism — identical inputs -> identical state + hash") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    const float throttle_sequence[] = {0.0f, 1.0f, 1.0f, 0.5f, -1.0f, 0.0f, 1.0f};
    auto run = [&]() {
        JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
        std::uint64_t hash = 1469598103934665603ull;
        for (int step = 0; step < 600; ++step) {
            const float throttle = throttle_sequence[step % 7];
            const float speed = 0.05f * static_cast<float>(step);
            const JCResult<JCVehicleEngineStepResult> result = jc_vehicle_engine_step(
                curves, state, JCVehicleEngineInput{throttle, speed, 1.0f / 120.0f});
            REQUIRE(result.has_value());
            state = result.value().state;
            hash = jc_vehicle_engine_state_hash(hash, state);
        }
        return std::pair<JCVehicleEngineState, std::uint64_t>{state, hash};
    };
    const auto first = run();
    const auto second = run();
    CHECK(first.second == second.second);
    CHECK(same_floats(&first.first.engine_rpm, &second.first.engine_rpm, 1));
    CHECK(same_floats(&first.first.clutch_slip_rpm, &second.first.clutch_slip_rpm, 1));
    CHECK(same_floats(&first.first.clutch_transmitted_torque,
                      &second.first.clutch_transmitted_torque, 1));
    CHECK(std::memcmp(&first.first.current_gear, &second.first.current_gear,
                      sizeof(first.first.current_gear)) == 0);
    // A different seed diverges (the hash carries the seed).
    CHECK(jc_vehicle_engine_state_hash(0u, first.first) !=
          jc_vehicle_engine_state_hash(1u, first.first));
    // A perturbed input diverges too (the gate is sensitivity, not noise).
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    const JCResult<JCVehicleEngineStepResult> a =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f});
    const JCResult<JCVehicleEngineStepResult> b =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{0.999f, 0.0f, 1.0f / 120.0f});
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(a.value().state.engine_rpm != b.value().state.engine_rpm);
}

TEST_CASE("vehicle engine: invalid inputs and curves stay structured") {
    const JCVehicleEngineCurves curves = sheldon_curves();
    const JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    // dt <= 0 and non-finite inputs are rejected, never coerced.
    CHECK_FALSE(
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, 0.0f, 0.0f}).has_value());
    CHECK_FALSE(
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, 0.0f, -1.0f}).has_value());
    CHECK_FALSE(
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{NAN, 0.0f, 1.0f / 120.0f})
            .has_value());
    CHECK_FALSE(
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, INFINITY, 1.0f / 120.0f})
            .has_value());
    // Broken curve sets are rejected.
    JCVehicleEngineCurves broken = sheldon_curves();
    broken.gear_count = 0;
    CHECK_FALSE(
        jc_vehicle_engine_step(broken, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f})
            .has_value());
    broken = sheldon_curves();
    broken.rpm_min = 0.0f;
    CHECK_FALSE(
        jc_vehicle_engine_step(broken, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f})
            .has_value());
    broken = sheldon_curves();
    broken.gear_ratios[1] = -1.0f;
    CHECK_FALSE(
        jc_vehicle_engine_step(broken, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f})
            .has_value());
    broken = sheldon_curves();
    broken.clutch_slip_rpm = NAN;
    CHECK_FALSE(
        jc_vehicle_engine_step(broken, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f})
            .has_value());
    // Non-finite state is rejected too.
    JCVehicleEngineState bad_state = state;
    bad_state.engine_rpm = NAN;
    CHECK_FALSE(
        jc_vehicle_engine_step(curves, bad_state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f})
            .has_value());
}

// ===========================================================================
// The `.pfx` curve decoder (section 7.4 member offsets)
// ===========================================================================

TEST_CASE("vehicle engine: decodes the synthetic section 7.4 payloads") {
    const std::vector<std::uint8_t> engine = sheldon_engine_payload();
    const std::vector<std::uint8_t> transmission = sheldon_transmission_payload();
    const JCResult<JCVehicleEngineCurves> result =
        jc_pfx_decode_vehicle_engine_curves(engine, transmission, 0.51f);
    REQUIRE(result.has_value());
    const JCVehicleEngineCurves &curves = result.value();
    CHECK(curves.rpm_min == 1000.0f);
    CHECK(curves.rpm_opt == 4800.0f);
    CHECK(curves.rpm_max == 9000.0f);
    CHECK(curves.peak_torque == 700.0f);
    CHECK(curves.torque_at_min == 0.5f);
    CHECK(curves.torque_at_max == 0.5f);
    CHECK(curves.resistance_at_min == 0.25f);
    CHECK(curves.resistance_at_opt == 0.35f);
    CHECK(curves.resistance_at_max == 1.0f);
    CHECK(curves.clutch_slip_rpm == 2000.0f);
    CHECK(curves.downshift_rpm == 3200.0f);
    CHECK(curves.upshift_rpm == 7000.0f);
    CHECK(curves.primary_ratio == 8.236f);
    CHECK(curves.clutch_delay == Approx(0.1f));
    CHECK(curves.reverse_ratio == 3.375f);
    CHECK(curves.wheel_radius == 0.51f);
    REQUIRE(curves.gear_count == 4u);
    CHECK(curves.gear_ratios[0] == 3.375f);
    CHECK(curves.gear_ratios[1] == 2.25f);
    CHECK(curves.gear_ratios[2] == 1.5f);
    CHECK(curves.gear_ratios[3] == 1.3f);
    // The decoded curves feed the engine model directly (the launch check).
    const JCVehicleEngineState state = jc_vehicle_engine_initial_state(curves);
    const JCResult<JCVehicleEngineStepResult> step =
        jc_vehicle_engine_step(curves, state, JCVehicleEngineInput{1.0f, 0.0f, 1.0f / 120.0f});
    REQUIRE(step.has_value());
    CHECK(step.value().derived.net_torque == 262.5f);
}

TEST_CASE("vehicle engine: the curve decoder rejects malformed and invalid bytes") {
    const std::vector<std::uint8_t> engine = sheldon_engine_payload();
    const std::vector<std::uint8_t> transmission = sheldon_transmission_payload();
    // Truncated fixed parts (malformed).
    std::vector<std::uint8_t> short_engine = engine;
    short_engine.resize(39);
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(short_engine, transmission, 0.51f).has_value());
    std::vector<std::uint8_t> short_trans = transmission;
    short_trans.resize(47);
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(engine, short_trans, 0.51f).has_value());
    // Zero gears / too many gears / truncated gear tail (malformed).
    std::vector<std::uint8_t> no_gears = transmission;
    std::memcpy(no_gears.data() + 0x1C, "\x00\x00\x00\x00", 4);
    auto zero_gears = jc_pfx_decode_vehicle_engine_curves(engine, no_gears, 0.51f);
    CHECK_FALSE(zero_gears.has_value());
    CHECK(zero_gears.error().code == JCErrorCode::malformed);
    std::vector<std::uint8_t> many_gears = transmission;
    std::memcpy(many_gears.data() + 0x1C, "\x11\x00\x00\x00", 4);
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(engine, many_gears, 0.51f).has_value());
    std::vector<std::uint8_t> truncated = transmission;
    truncated.resize(52); // cuts the inline gear tail
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(engine, truncated, 0.51f).has_value());
    // Non-finite members (invalid_argument).
    std::vector<std::uint8_t> nan_engine = engine;
    const float nan_value = NAN;
    std::memcpy(nan_engine.data() + 0x0C, &nan_value, 4); // peak torque
    auto nan_result = jc_pfx_decode_vehicle_engine_curves(nan_engine, transmission, 0.51f);
    CHECK_FALSE(nan_result.has_value());
    CHECK(nan_result.error().code == JCErrorCode::invalid_argument);
    // Non-positive / non-finite wheel radius (invalid_argument).
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(engine, transmission, 0.0f).has_value());
    CHECK_FALSE(jc_pfx_decode_vehicle_engine_curves(engine, transmission, NAN).has_value());
    // Errors carry the source label.
    CHECK(nan_result.error().source == "PFX");
}

// ===========================================================================
// The Jolt VehicleConstraint backend (section 7.12 mapping)
// ===========================================================================

TEST_CASE("vehicle backend: the chassis rests on the static ground") {
    JCPhysicsWorld world;
    add_ground(world);
    const JCResult<std::uint32_t> vehicle =
        world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
    REQUIRE(vehicle.has_value());
    CHECK(world.vehicle_count() == 1u);
    for (int i = 0; i < 600; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
    REQUIRE(state.has_value());
    // Four grounded wheels on flat ground (the four-wheel spawn contract).
    CHECK(state.value().grounded_wheels == 4u);
    for (const JCPhysicsVehicleWheelState &wheel : state.value().wheels)
        CHECK(wheel.contact);
    // The chassis rests above the ground plane, inside the suspension
    // travel. A parked chassis legitimately sleeps after the settle (the
    // wake path is gated by its own test below), so no active check here.
    CHECK(state.value().transform.position[1] > 0.2f);
    CHECK(state.value().transform.position[1] < 2.0f);
    // The spring mapping is reported (the section 7.12 kN/m + gravity-scale
    // derivation: 30 kN/m at |g| = 22 -> ~2.38 Hz for a 300 kg quarter mass).
    CHECK(state.value().suspension_frequency_hz[0] == Approx(2.383f).margin(0.01f));
    CHECK(state.value().suspension_damping_ratio[0] > 0.05f);
}

TEST_CASE("vehicle backend: bit-exact recreation (identical builds -> identical hash)") {
    auto build_and_run = []() {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
        REQUIRE(vehicle.has_value());
        world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{0.5f, 0.0f, 0.0f, false});
        world.set_vehicle_engine_output(vehicle.value(),
                                        JCPhysicsVehicleEngineOutput{3000.0f, 0.0f});
        for (int i = 0; i < 480; ++i)
            REQUIRE(world.step());
        const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
        REQUIRE(state.has_value());
        return state.value();
    };
    const JCPhysicsVehicleState first = build_and_run();
    const JCPhysicsVehicleState second = build_and_run();
    // Bit-exact: same float bits everywhere + the same canonical hash.
    CHECK(same_floats(first.transform.position.data(), second.transform.position.data(), 3));
    CHECK(same_floats(first.transform.rotation.data(), second.transform.rotation.data(), 4));
    for (std::size_t i = 0; i < 4; ++i) {
        CHECK(same_floats(&first.wheels[i].suspension_length, &second.wheels[i].suspension_length,
                          1));
        CHECK(
            same_floats(&first.wheels[i].angular_velocity, &second.wheels[i].angular_velocity, 1));
        CHECK(first.wheels[i].contact == second.wheels[i].contact);
    }
    CHECK(jc_vehicle_state_hash(0u, first) == jc_vehicle_state_hash(0u, second));
    CHECK(jc_vehicle_state_hash(7u, first) != jc_vehicle_state_hash(8u, first));
}

TEST_CASE("vehicle backend: the native axle force drives the chassis") {
    auto run = [](float axle_force) {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
        REQUIRE(vehicle.has_value());
        // Settle first (no drive), then wire the engine model's axle force.
        for (int i = 0; i < 240; ++i)
            REQUIRE(world.step());
        world.set_vehicle_engine_output(vehicle.value(),
                                        JCPhysicsVehicleEngineOutput{axle_force, 0.0f});
        for (int i = 0; i < 360; ++i)
            REQUIRE(world.step());
        const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
        REQUIRE(state.has_value());
        return state.value();
    };
    const JCPhysicsVehicleState forward = run(5000.0f);
    // Forward = (0, 0, 1): positive axle force moves the chassis along +Z.
    CHECK(forward.transform.position[2] > 1.0f);
    CHECK(forward.grounded_wheels >= 2u);
    const JCPhysicsVehicleState reverse = run(-5000.0f);
    // Negative axle force (the engine model's reverse direction) moves -Z.
    CHECK(reverse.transform.position[2] < -1.0f);
    // The two runs are deterministic against each other (same bits).
    const JCPhysicsVehicleState forward_again = run(5000.0f);
    CHECK(
        same_floats(forward.transform.position.data(), forward_again.transform.position.data(), 3));
    CHECK(jc_vehicle_state_hash(0u, forward) == jc_vehicle_state_hash(0u, forward_again));
    // The engine output is carried as checkpoint state and reported.
    CHECK(forward.engine_output.axle_force == 5000.0f);
    // set_vehicle_engine_state carries the native RPM/gear/slip/torque.
    // (Checked through the carrier gate below; here the wiring is the gate.)
}

TEST_CASE("vehicle backend: steering sign is negated at the Jolt call site") {
    JCPhysicsWorld world;
    add_ground(world);
    const JCResult<std::uint32_t> vehicle =
        world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
    REQUIRE(vehicle.has_value());
    for (int i = 0; i < 240; ++i)
        REQUIRE(world.step());
    // Drive forward and command a RIGHT steer (+1, the native convention).
    world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{1.0f, 1.0f, 0.0f, false});
    world.set_vehicle_engine_output(vehicle.value(), JCPhysicsVehicleEngineOutput{5000.0f, 0.0f});
    for (int i = 0; i < 240; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
    REQUIRE(state.has_value());
    // Facing +Z with +Y up, a right turn rotates the forward vector toward
    // +X (right = up x forward). The M33 negation is what makes the native
    // +1 = right convention hold at the Jolt call site. The yaw is read
    // from the chassis rotation quaternion: forward = R * (0, 0, 1) (the
    // rotation is (x, y, z, w)).
    const float x = state.value().transform.rotation[0];
    const float y = state.value().transform.rotation[1];
    const float z = state.value().transform.rotation[2];
    const float w = state.value().transform.rotation[3];
    // R * (0,0,1) X lane = 2 * (x*z + w*y).
    const float forward_x = 2.0f * (x * z + w * y);
    CHECK(forward_x > 0.0f);
    // The steered wheels report a nonzero steer angle (the input reached
    // the Jolt wheels; the sign convention inside Jolt is its own).
    bool any_steered = false;
    for (const JCPhysicsVehicleWheelState &wheel : state.value().wheels)
        any_steered = any_steered || wheel.steer_angle != 0.0f;
    CHECK(any_steered);
}

TEST_CASE("vehicle drive step: throttle -> RPM/clutch -> axle force -> chassis") {
    // The W7.3 drive wiring in pure form: each fixed tick reads the chassis
    // state, steps the native RPM/clutch model, and feeds the model's axle
    // force + the driver input back into the Jolt vehicle. Forward, reverse
    // and determinism are gated end to end (the headless drive test).
    const auto run = [](float throttle, int ticks) {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
        REQUIRE(vehicle.has_value());
        for (int i = 0; i < 240; ++i)
            REQUIRE(world.step());
        const JCVehicleEngineCurves curves = sheldon_curves();
        JCVehicleEngineState engine = jc_vehicle_engine_initial_state(curves);
        float peak_axle = 0.0f;
        bool saw_reverse_gear = false;
        for (int i = 0; i < ticks; ++i) {
            const JCResult<JCPhysicsVehicleState> read = world.get_vehicle_state(vehicle.value());
            REQUIRE(read.has_value());
            const float x = read.value().transform.rotation[0];
            const float y = read.value().transform.rotation[1];
            const float z = read.value().transform.rotation[2];
            const float w = read.value().transform.rotation[3];
            const float forward[3] = {2.0f * (x * z + w * y), 2.0f * (y * z - w * x),
                                      1.0f - 2.0f * (x * x + y * y)};
            const float forward_speed = forward[0] * read.value().linear_velocity[0] +
                                        forward[1] * read.value().linear_velocity[1] +
                                        forward[2] * read.value().linear_velocity[2];
            JCVehicleEngineInput input;
            input.throttle = throttle;
            input.forward_speed = forward_speed;
            input.dt = 1.0f / 120.0f;
            const JCResult<JCVehicleEngineStepResult> stepped =
                jc_vehicle_engine_step(curves, engine, input);
            REQUIRE(stepped.has_value());
            engine = stepped.value().state;
            peak_axle = std::max(peak_axle, std::abs(stepped.value().derived.axle_force));
            saw_reverse_gear = saw_reverse_gear || engine.current_gear == -1;
            world.set_vehicle_input(vehicle.value(),
                                    JCPhysicsVehicleInput{throttle, 0.0f, 0.0f, false});
            world.set_vehicle_engine_output(
                vehicle.value(), JCPhysicsVehicleEngineOutput{stepped.value().derived.axle_force,
                                                              stepped.value().derived.omega});
            world.set_vehicle_engine_state(vehicle.value(), engine);
            REQUIRE(world.step());
        }
        const JCResult<JCPhysicsVehicleState> final = world.get_vehicle_state(vehicle.value());
        REQUIRE(final.has_value());
        return std::make_tuple(final.value(), engine, peak_axle, saw_reverse_gear);
    };

    const auto forward = run(1.0f, 480);
    // Forward = +Z; the engine model produced a positive axle force and the
    // chassis moved.
    CHECK(std::get<0>(forward).transform.position[2] > 1.0f);
    CHECK(std::get<2>(forward) > 1000.0f);
    CHECK(std::get<1>(forward).engine_rpm > sheldon_curves().rpm_min);
    CHECK(std::get<1>(forward).current_gear >= 0);

    const auto reverse = run(-1.0f, 480);
    CHECK(std::get<0>(reverse).transform.position[2] < -1.0f);
    CHECK(std::get<3>(reverse)); // the negative throttle selected gear -1

    // Determinism: identical input sequences -> bit-identical chassis state
    // and engine state (the pure model is the authority).
    const auto forward_again = run(1.0f, 480);
    CHECK(same_floats(std::get<0>(forward).transform.position.data(),
                      std::get<0>(forward_again).transform.position.data(), 3));
    CHECK(same_floats(&std::get<1>(forward).engine_rpm, &std::get<1>(forward_again).engine_rpm, 1));
    CHECK(jc_vehicle_state_hash(0u, std::get<0>(forward)) ==
          jc_vehicle_state_hash(0u, std::get<0>(forward_again)));

    // Braking: after the chassis moves, full brake with no drive torque slows
    // it down (the Jolt brake path through the driver input).
    {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
        REQUIRE(vehicle.has_value());
        for (int i = 0; i < 240; ++i)
            REQUIRE(world.step());
        world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{1.0f, 0.0f, 0.0f, false});
        world.set_vehicle_engine_output(vehicle.value(),
                                        JCPhysicsVehicleEngineOutput{6000.0f, 0.0f});
        for (int i = 0; i < 240; ++i)
            REQUIRE(world.step());
        const float moving = world.get_vehicle_state(vehicle.value()).value().linear_velocity[2];
        REQUIRE(moving > 0.5f);
        world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{0.0f, 0.0f, 1.0f, false});
        world.set_vehicle_engine_output(vehicle.value(), JCPhysicsVehicleEngineOutput{});
        for (int i = 0; i < 120; ++i)
            REQUIRE(world.step());
        const float braked = world.get_vehicle_state(vehicle.value()).value().linear_velocity[2];
        CHECK(braked < moving);
    }
}

TEST_CASE("vehicle backend: a nonzero input wakes a sleeping chassis") {
    JCPhysicsWorld world;
    add_ground(world);
    const JCResult<std::uint32_t> vehicle =
        world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
    REQUIRE(vehicle.has_value());
    // Settle for 10 s: the parked chassis sleeps (the M30 precedent: a
    // sleeping chassis ignores driver input).
    for (int i = 0; i < 1200; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsVehicleState> asleep = world.get_vehicle_state(vehicle.value());
    REQUIRE(asleep.has_value());
    CHECK_FALSE(asleep.value().chassis_active);
    // Any nonzero input wakes it before the input is applied.
    world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{0.5f, 0.0f, 0.0f, false});
    const JCResult<JCPhysicsVehicleState> awake = world.get_vehicle_state(vehicle.value());
    REQUIRE(awake.has_value());
    CHECK(awake.value().chassis_active);
    // Zero input on a parked vehicle leaves it asleep (the contract).
    world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{0.0f, 0.0f, 0.0f, false});
    for (int i = 0; i < 1200; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsVehicleState> parked = world.get_vehicle_state(vehicle.value());
    REQUIRE(parked.has_value());
    CHECK_FALSE(parked.value().chassis_active);
}

TEST_CASE("vehicle backend: the clutch stand-in readback follows the policy") {
    // jolt_engine mode: the configured strength is the labelled stand-in
    // max(derived, 100) — the Sheldon derived value 1.253 floors to 100.
    {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::jolt_engine));
        REQUIRE(vehicle.has_value());
        const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
        REQUIRE(state.has_value());
        CHECK(state.value().clutch_strength == kJCVehicleClutchStandInFloor);
        CHECK(state.value().clutch_strength_derived == Approx(1.2533f).margin(0.001f));
        CHECK(state.value().clutch_slip_rpm == 2000.0f);
        CHECK(state.value().drive_mode == JCPhysicsVehicleDriveMode::jolt_engine);
    }
    // native mode: the Jolt clutch is disengaged with the labelled 1e-6
    // epsilon (Jolt asserts strength > 0; the engine model owns the clutch);
    // the derived value and the slip RPM stay reported.
    {
        JCPhysicsWorld world;
        add_ground(world);
        const JCResult<std::uint32_t> vehicle =
            world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
        REQUIRE(vehicle.has_value());
        const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
        REQUIRE(state.has_value());
        CHECK(state.value().clutch_strength == 1.0e-6f);
        CHECK(state.value().clutch_strength_derived == Approx(1.2533f).margin(0.001f));
    }
}

TEST_CASE("vehicle backend: the Jolt engine mode drives through the mapped curves") {
    // The reference-faithful backend: no native engine output is wired; the
    // Jolt WheeledVehicleController engine (mapped from the curves, clutch
    // stand-in 100) drives the chassis on flat ground.
    JCPhysicsWorld world;
    add_ground(world);
    const JCResult<std::uint32_t> vehicle =
        world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::jolt_engine));
    REQUIRE(vehicle.has_value());
    for (int i = 0; i < 240; ++i)
        REQUIRE(world.step());
    world.set_vehicle_input(vehicle.value(), JCPhysicsVehicleInput{1.0f, 0.0f, 0.0f, false});
    for (int i = 0; i < 600; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsVehicleState> state = world.get_vehicle_state(vehicle.value());
    REQUIRE(state.has_value());
    CHECK(state.value().transform.position[2] > 1.0f);
    CHECK(state.value().grounded_wheels >= 2u);
}

TEST_CASE("vehicle backend: invalid descriptions stay structured") {
    JCPhysicsWorld world;
    add_ground(world);
    // A static chassis is rejected.
    JCPhysicsVehicleDesc desc = vehicle_desc(JCPhysicsVehicleDriveMode::native);
    desc.chassis.motion = JCPhysicsMotionKind::static_;
    auto result = world.add_vehicle(desc);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
    // One driven wheel is rejected (the differential needs the rear pair).
    desc = vehicle_desc(JCPhysicsVehicleDriveMode::native);
    desc.wheels[3].driven = false;
    result = world.add_vehicle(desc);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
    // A non-finite wheel float is rejected.
    desc = vehicle_desc(JCPhysicsVehicleDriveMode::native);
    desc.wheels[0].radius = NAN;
    result = world.add_vehicle(desc);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
    // An empty gear list is rejected.
    desc = vehicle_desc(JCPhysicsVehicleDriveMode::native);
    desc.engine.gear_count = 0;
    result = world.add_vehicle(desc);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
    // A zero-length forward vector is rejected.
    desc = vehicle_desc(JCPhysicsVehicleDriveMode::native);
    desc.forward = {0.0f, 0.0f, 0.0f};
    result = world.add_vehicle(desc);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("vehicle backend: handle bounds and the engine-state carrier") {
    JCPhysicsWorld world;
    add_ground(world);
    const JCResult<std::uint32_t> vehicle =
        world.add_vehicle(vehicle_desc(JCPhysicsVehicleDriveMode::native));
    REQUIRE(vehicle.has_value());
    // Out-of-range readbacks are structured.
    CHECK_FALSE(world.get_vehicle_state(99u).has_value());
    CHECK(world.get_vehicle_state(99u).error().code == JCErrorCode::out_of_range);
    // Out-of-range setters are documented no-ops (no crash, no state).
    world.set_vehicle_input(99u, JCPhysicsVehicleInput{1.0f, 1.0f, 1.0f, true});
    world.set_vehicle_engine_state(99u, JCVehicleEngineState{});
    world.set_vehicle_engine_output(99u, JCPhysicsVehicleEngineOutput{1.0f, 1.0f});
    // The native engine state is carried verbatim (checkpoint state) and
    // changes the canonical hash (a lost state must diverge).
    const JCResult<JCPhysicsVehicleState> before = world.get_vehicle_state(vehicle.value());
    REQUIRE(before.has_value());
    JCVehicleEngineState state = jc_vehicle_engine_initial_state(sheldon_curves());
    state.engine_rpm = 4321.0f;
    state.current_gear = 2;
    state.clutch_slip_rpm = 123.0f;
    state.clutch_transmitted_torque = -45.0f;
    world.set_vehicle_engine_state(vehicle.value(), state);
    const JCResult<JCPhysicsVehicleState> after = world.get_vehicle_state(vehicle.value());
    REQUIRE(after.has_value());
    CHECK(before.value().engine_state.engine_rpm == 1000.0f); // idle initial state
    CHECK(after.value().engine_state.engine_rpm == 4321.0f);
    CHECK(after.value().engine_state.current_gear == 2);
    CHECK(jc_vehicle_state_hash(0u, before.value()) != jc_vehicle_state_hash(0u, after.value()));
    // Non-finite engine outputs are zeroed (labelled policy: never reach
    // the solver); finite ones pass verbatim.
    world.set_vehicle_engine_output(vehicle.value(), JCPhysicsVehicleEngineOutput{NAN, INFINITY});
    const JCResult<JCPhysicsVehicleState> zeroed = world.get_vehicle_state(vehicle.value());
    REQUIRE(zeroed.has_value());
    CHECK(zeroed.value().engine_output.axle_force == 0.0f);
    CHECK(zeroed.value().engine_output.engine_omega == 0.0f);
}
