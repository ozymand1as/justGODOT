// Step 8 part 2 (docs/next-steps.md): the NATIVE RPM/clutch engine model.
// See the contract comments in vehicle_engine.hpp for the formula chain
// (docs/decoding-reference.md section 7.12), the `.pfx` member offsets
// (section 7.4) and the decoded-vs-native provenance labels.
#include "physics/vehicle_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

namespace just_godot {
namespace {

// Little-endian float read at `offset` within `payload`; the host byte order
// is never assumed (the PFX grammar is little-endian, section 7.1).
bool read_f32_le(const std::span<const std::uint8_t> &payload, std::size_t offset, float &out) {
    if (offset + sizeof(float) > payload.size())
        return false;
    std::uint32_t bits = 0;
    for (std::size_t i = 0; i < sizeof(float); ++i)
        bits |= static_cast<std::uint32_t>(payload[offset + i]) << (8 * i);
    std::memcpy(&out, &bits, sizeof(out));
    return true;
}

bool read_u32_le(const std::span<const std::uint8_t> &payload, std::size_t offset,
                 std::uint32_t &out) {
    if (offset + sizeof(std::uint32_t) > payload.size())
        return false;
    out = 0;
    for (std::size_t i = 0; i < sizeof(std::uint32_t); ++i)
        out |= static_cast<std::uint32_t>(payload[offset + i]) << (8 * i);
    return true;
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

float clampf(float value, float low, float high) noexcept {
    return value < low ? low : (value > high ? high : value);
}

// Piecewise linear interpolation through (rpm0, value0), (rpm1, value1),
// (rpm2, value2); the reference curve_interp: degenerate ordering (rpm1 <=
// rpm0 or rpm2 <= rpm1) returns value0, the left segment covers rpm <= rpm1.
float curve_interp(float rpm, float rpm0, float value0, float rpm1, float value1, float rpm2,
                   float value2) noexcept {
    if (!(rpm1 > rpm0) || !(rpm2 > rpm1))
        return value0;
    if (rpm <= rpm1)
        return value0 + (value1 - value0) * (rpm - rpm0) / (rpm1 - rpm0);
    return value1 + (value2 - value1) * (rpm - rpm1) / (rpm2 - rpm1);
}

// The normalized RPM frame of the curves (the reference mapping policy):
// rpm_opt >= rpm_min and rpm_max >= rpm_opt. Deterministic; degenerate
// authored orderings collapse instead of failing (the reference normalizes).
struct RpmFrame {
    float rpm_min;
    float rpm_opt;
    float rpm_max;
};

RpmFrame normalized_rpm_frame(const JCVehicleEngineCurves &curves) noexcept {
    const float rpm_min = curves.rpm_min;
    const float rpm_opt = curves.rpm_opt > rpm_min ? curves.rpm_opt : rpm_min;
    const float rpm_max = curves.rpm_max > rpm_opt ? curves.rpm_max : rpm_opt;
    return {rpm_min, rpm_opt, rpm_max};
}

// The rejection reason of validate_curves (offset + reason; the caller turns
// it into the structured JCError — no hidden error buffer).
struct CurveRejection {
    JCOffset offset = 0;
    const char *reason = nullptr;
};

// Validates the curve set for the step (the reference authored gate, ported):
// every float finite, rpm_min > 0, peak_torque > 0, clutch_slip_rpm > 0,
// primary_ratio > 0, wheel_radius > 0, gear_count in 1..kJCVehicleMaxGears,
// every gear finite and > 0, reverse/upshift/downshift thresholds >= 0.
// Returns nullopt when valid, else the first rejection. Deterministic.
std::optional<CurveRejection> validate_curves(const JCVehicleEngineCurves &curves) {
    const float floats[] = {
        curves.peak_torque,       curves.torque_at_min,     curves.torque_at_max,
        curves.resistance_at_min, curves.resistance_at_opt, curves.resistance_at_max,
        curves.rpm_min,           curves.rpm_opt,           curves.rpm_max,
        curves.clutch_slip_rpm,   curves.primary_ratio,     curves.reverse_ratio,
        curves.upshift_rpm,       curves.downshift_rpm,     curves.clutch_delay,
        curves.wheel_radius};
    for (const float value : floats) {
        if (!std::isfinite(value))
            return CurveRejection{0, "non-finite curve value"};
    }
    if (!(curves.rpm_min > 0.0f) || !(curves.peak_torque > 0.0f) ||
        !(curves.clutch_slip_rpm > 0.0f) || !(curves.primary_ratio > 0.0f) ||
        !(curves.wheel_radius > 0.0f))
        return CurveRejection{0, "curve values must be positive where required"};
    if (curves.gear_count == 0 || curves.gear_count > kJCVehicleMaxGears)
        return CurveRejection{0, "gear count outside 1..kJCVehicleMaxGears"};
    for (std::size_t i = 0; i < curves.gear_count; ++i) {
        const float ratio = curves.gear_ratios[i];
        if (!std::isfinite(ratio) || !(ratio > 0.0f))
            return CurveRejection{i, "gear ratio must be finite and positive"};
    }
    if (curves.reverse_ratio < 0.0f || curves.upshift_rpm < 0.0f || curves.downshift_rpm < 0.0f)
        return CurveRejection{0, "reverse/upshift/downshift thresholds must be >= 0"};
    return std::nullopt;
}

} // namespace

JCResult<JCVehicleEngineCurves>
jc_pfx_decode_vehicle_engine_curves(std::span<const std::uint8_t> engine_payload,
                                    std::span<const std::uint8_t> transmission_payload,
                                    float wheel_radius, std::string_view source) {
    // Engine fixed part: 0x28 bytes (section 7.4).
    constexpr std::size_t kEngineFixed = 0x28;
    if (engine_payload.size() < kEngineFixed)
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::malformed, source, 0, "engine payload shorter than the 0x28 fixed part"));
    JCVehicleEngineCurves curves{};
    struct EngineField {
        std::size_t offset;
        float *slot;
        const char *name;
    };
    const EngineField engine_fields[] = {
        {0x00, &curves.rpm_min, "rpm_min"},
        {0x04, &curves.rpm_opt, "rpm_opt"},
        {0x08, &curves.rpm_max, "rpm_max"},
        {0x0C, &curves.peak_torque, "peak_torque"},
        {0x10, &curves.torque_at_min, "torque_at_min"},
        {0x14, &curves.torque_at_max, "torque_at_max"},
        {0x18, &curves.resistance_at_min, "resistance_at_min"},
        {0x1C, &curves.resistance_at_opt, "resistance_at_opt"},
        {0x20, &curves.resistance_at_max, "resistance_max"},
        {0x24, &curves.clutch_slip_rpm, "clutch_slip_rpm"},
    };
    for (const EngineField &field : engine_fields) {
        if (!read_f32_le(engine_payload, field.offset, *field.slot))
            return JCResult<JCVehicleEngineCurves>::err(
                make_error(JCErrorCode::malformed, source, field.offset,
                           std::string("truncated engine member ") + field.name));
        if (!std::isfinite(*field.slot))
            return JCResult<JCVehicleEngineCurves>::err(
                make_error(JCErrorCode::invalid_argument, source, field.offset,
                           std::string("non-finite engine member ") + field.name));
    }

    // Transmission fixed part: 0x30 bytes (section 7.4). The 0x00 word and
    // the 0x24 wheel-torque-ratios header stay raw (ignored, section 7.1
    // convention); the gears array header sits at 0x18.
    constexpr std::size_t kTransmissionFixed = 0x30;
    if (transmission_payload.size() < kTransmissionFixed)
        return JCResult<JCVehicleEngineCurves>::err(
            make_error(JCErrorCode::malformed, source, 0,
                       "transmission payload shorter than the 0x30 fixed part"));
    float downshift = 0.0f;
    float upshift = 0.0f;
    if (!read_f32_le(transmission_payload, 0x04, downshift) || !std::isfinite(downshift))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0x04, "non-finite transmission downshift_rpm"));
    if (!read_f32_le(transmission_payload, 0x08, upshift) || !std::isfinite(upshift))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0x08, "non-finite transmission upshift_rpm"));
    float primary = 0.0f;
    float clutch_delay = 0.0f;
    float reverse = 0.0f;
    if (!read_f32_le(transmission_payload, 0x0C, primary) || !std::isfinite(primary))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0x0C, "non-finite transmission primary_ratio"));
    if (!read_f32_le(transmission_payload, 0x10, clutch_delay) || !std::isfinite(clutch_delay))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0x10, "non-finite transmission clutch_delay"));
    if (!read_f32_le(transmission_payload, 0x14, reverse) || !std::isfinite(reverse))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0x14, "non-finite transmission reverse_ratio"));
    std::uint32_t gear_count = 0;
    if (!read_u32_le(transmission_payload, 0x1C, gear_count))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::malformed, source, 0x1C, "truncated transmission gears array header"));
    if (gear_count == 0)
        return JCResult<JCVehicleEngineCurves>::err(
            make_error(JCErrorCode::malformed, source, 0x1C, "transmission declares no gears"));
    if (gear_count > kJCVehicleMaxGears)
        return JCResult<JCVehicleEngineCurves>::err(
            make_error(JCErrorCode::malformed, source, 0x1C,
                       "transmission gear count above kJCVehicleMaxGears"));
    // Inline elements: the gears floats start at the payload tail (section
    // 7.1: arrays append their elements in member order after the fixed
    // part); the wheel-torque-ratios elements (if any) follow and stay raw.
    const std::size_t gears_offset = kTransmissionFixed;
    if (gears_offset + static_cast<std::size_t>(gear_count) * sizeof(float) >
        transmission_payload.size())
        return JCResult<JCVehicleEngineCurves>::err(
            make_error(JCErrorCode::malformed, source, gears_offset,
                       "truncated transmission gear element region"));
    for (std::uint32_t i = 0; i < gear_count; ++i) {
        float ratio = 0.0f;
        if (!read_f32_le(transmission_payload, gears_offset + i * sizeof(float), ratio))
            return JCResult<JCVehicleEngineCurves>::err(
                make_error(JCErrorCode::malformed, source, gears_offset + i * sizeof(float),
                           "truncated transmission gear element"));
        if (!std::isfinite(ratio))
            return JCResult<JCVehicleEngineCurves>::err(
                make_error(JCErrorCode::invalid_argument, source, gears_offset + i * sizeof(float),
                           "non-finite transmission gear ratio"));
        curves.gear_ratios[i] = ratio;
    }
    if (!std::isfinite(wheel_radius) || !(wheel_radius > 0.0f))
        return JCResult<JCVehicleEngineCurves>::err(make_error(
            JCErrorCode::invalid_argument, source, 0, "wheel_radius must be finite and positive"));

    curves.downshift_rpm = downshift;
    curves.upshift_rpm = upshift;
    curves.primary_ratio = primary;
    curves.clutch_delay = clutch_delay;
    curves.reverse_ratio = reverse;
    curves.wheel_radius = wheel_radius;
    curves.gear_count = gear_count;
    return JCResult<JCVehicleEngineCurves>::ok(std::move(curves));
}

float jc_vehicle_engine_net_torque(const JCVehicleEngineCurves &curves, float rpm) noexcept {
    if (!std::isfinite(rpm))
        return 0.0f;
    const RpmFrame frame = normalized_rpm_frame(curves);
    const float clamped = clampf(rpm, frame.rpm_min, frame.rpm_max);
    // f_t: the authored fractions with the labelled 1.0 at the optimum RPM
    // (the `.pfx` carries no opt fraction); clamped to [0, 1] (reference).
    const float f_t = clampf(curve_interp(clamped, frame.rpm_min, curves.torque_at_min,
                                          frame.rpm_opt, 1.0f, frame.rpm_max, curves.torque_at_max),
                             0.0f, 1.0f);
    // f_r: the authored loss fractions, clamped to [0, 0.95] (section 7.12).
    const float f_r =
        clampf(curve_interp(clamped, frame.rpm_min, curves.resistance_at_min, frame.rpm_opt,
                            curves.resistance_at_opt, frame.rpm_max, curves.resistance_at_max),
               0.0f, kJCVehicleResistanceClamp);
    return curves.peak_torque * f_t * (1.0f - f_r);
}

float jc_vehicle_clutch_strength_derived(float net_torque_at_min, float clutch_slip_rpm) noexcept {
    if (!std::isfinite(net_torque_at_min) || !std::isfinite(clutch_slip_rpm) ||
        !(clutch_slip_rpm > 0.0f) || !(net_torque_at_min > 0.0f))
        return 0.0f;
    const float slip_rad_per_sec = clutch_slip_rpm * kJCVehicleRpmToOmega;
    if (!(slip_rad_per_sec > 0.0f))
        return 0.0f;
    return net_torque_at_min / slip_rad_per_sec;
}

float jc_vehicle_clutch_stand_in_strength(float derived_strength) noexcept {
    if (!std::isfinite(derived_strength) || derived_strength < 0.0f)
        return kJCVehicleClutchStandInFloor;
    return derived_strength > kJCVehicleClutchStandInFloor ? derived_strength
                                                           : kJCVehicleClutchStandInFloor;
}

JCVehicleEngineState jc_vehicle_engine_initial_state(const JCVehicleEngineCurves &curves) noexcept {
    JCVehicleEngineState state{};
    state.engine_rpm = curves.rpm_min;
    state.clutch_slip_rpm = 0.0f;
    state.clutch_transmitted_torque = 0.0f;
    state.current_gear = 0;
    return state;
}

JCResult<JCVehicleEngineStepResult> jc_vehicle_engine_step(const JCVehicleEngineCurves &curves,
                                                           const JCVehicleEngineState &state,
                                                           const JCVehicleEngineInput &input) {
    if (const std::optional<CurveRejection> rejection = validate_curves(curves))
        return JCResult<JCVehicleEngineStepResult>::err(make_error(
            JCErrorCode::invalid_argument, "vehicle_engine", rejection->offset, rejection->reason));
    if (!std::isfinite(input.throttle) || !std::isfinite(input.forward_speed) ||
        !std::isfinite(input.dt))
        return JCResult<JCVehicleEngineStepResult>::err(make_error(
            JCErrorCode::invalid_argument, "vehicle_engine", 0, "non-finite step input"));
    if (!(input.dt > 0.0f))
        return JCResult<JCVehicleEngineStepResult>::err(
            make_error(JCErrorCode::invalid_argument, "vehicle_engine", 0, "dt must be positive"));
    if (!std::isfinite(state.engine_rpm) || !std::isfinite(state.clutch_slip_rpm) ||
        !std::isfinite(state.clutch_transmitted_torque))
        return JCResult<JCVehicleEngineStepResult>::err(make_error(
            JCErrorCode::invalid_argument, "vehicle_engine", 0, "non-finite engine state"));

    JCVehicleEngineStepResult result{};
    JCVehicleEngineState next = state;
    JCVehicleEngineDerived &derived = result.derived;

    // 1. Gear demand (the reference order): negative throttle selects
    //    reverse; positive after reverse returns to neutral 0. Demand
    //    selection, not a threshold shift (never sets shift.shifted).
    const float throttle = clampf(input.throttle, -1.0f, 1.0f);
    if (throttle < -kJCVehicleGearSelectThreshold) {
        next.current_gear = -1;
    } else if (throttle > kJCVehicleGearSelectThreshold && next.current_gear < 0) {
        next.current_gear = 0;
    }

    // 2. One threshold shift per step (section 7.12). Zero authored
    //    thresholds fall back to rpm_opt / rpm_min (NATIVE policy).
    const RpmFrame frame = normalized_rpm_frame(curves);
    const float upshift_rpm = curves.upshift_rpm > 0.0f ? curves.upshift_rpm : frame.rpm_opt;
    const float downshift_rpm = curves.downshift_rpm > 0.0f ? curves.downshift_rpm : frame.rpm_min;
    if (next.current_gear >= 0 && state.engine_rpm >= upshift_rpm &&
        static_cast<std::size_t>(next.current_gear) + 1 < curves.gear_count) {
        result.shift.shifted = true;
        result.shift.from_gear = next.current_gear;
        ++next.current_gear;
        result.shift.to_gear = next.current_gear;
        result.shift.shift_rpm = state.engine_rpm;
        result.shift.threshold_rpm = upshift_rpm;
        result.shift.up = true;
    } else if (next.current_gear > 0 && state.engine_rpm <= downshift_rpm) {
        result.shift.shifted = true;
        result.shift.from_gear = next.current_gear;
        --next.current_gear;
        result.shift.to_gear = next.current_gear;
        result.shift.shift_rpm = state.engine_rpm;
        result.shift.threshold_rpm = downshift_rpm;
        result.shift.up = false;
    }

    // 3. Gear ratio, total ratio and direction. Reverse negates the authored
    //    reverse magnitude (gears[0] fallback when it is zero) — the
    //    reference gear indexing.
    float gear_ratio = 0.0f;
    if (next.current_gear < 0) {
        const float reverse =
            curves.reverse_ratio > 0.0f ? curves.reverse_ratio : curves.gear_ratios[0];
        gear_ratio = -reverse;
    } else {
        const std::size_t gear = static_cast<std::size_t>(std::min<std::int32_t>(
            next.current_gear, static_cast<std::int32_t>(curves.gear_count) - 1));
        gear_ratio = curves.gear_ratios[gear];
    }
    derived.gear_ratio = gear_ratio;
    derived.ratio = curves.primary_ratio * gear_ratio;
    derived.direction = derived.ratio < 0.0f ? -1.0f : 1.0f;

    // 4. The section 7.12 chain. T_net from the authored piecewise curves at
    //    the pre-update (clamped) RPM; wheel_rpm from the forward speed.
    derived.f_t = clampf(curve_interp(clampf(state.engine_rpm, frame.rpm_min, frame.rpm_max),
                                      frame.rpm_min, curves.torque_at_min, frame.rpm_opt, 1.0f,
                                      frame.rpm_max, curves.torque_at_max),
                         0.0f, 1.0f);
    derived.f_r =
        clampf(curve_interp(clampf(state.engine_rpm, frame.rpm_min, frame.rpm_max), frame.rpm_min,
                            curves.resistance_at_min, frame.rpm_opt, curves.resistance_at_opt,
                            frame.rpm_max, curves.resistance_at_max),
               0.0f, kJCVehicleResistanceClamp);
    derived.net_torque = curves.peak_torque * derived.f_t * (1.0f - derived.f_r);
    derived.wheel_rpm =
        input.forward_speed / curves.wheel_radius * derived.ratio * kJCVehicleOmegaToRpm;
    derived.slip = state.engine_rpm - derived.wheel_rpm;
    derived.engagement = clampf(derived.slip / curves.clutch_slip_rpm, 0.0f, 1.0f);
    derived.engine_torque = std::fabs(throttle) * derived.net_torque;
    derived.transmitted = derived.engine_torque * derived.engagement;
    derived.axle_force =
        derived.direction * derived.transmitted * std::fabs(derived.ratio) / curves.wheel_radius;
    derived.omega = state.engine_rpm * kJCVehicleRpmToOmega;

    // 5. RPM update + clamp (NATIVE inertia 0.5 / damping 0.2: Jolt defaults,
    //    not authored — section 7.12).
    const float angular_accel =
        (derived.engine_torque - derived.transmitted - kJCVehicleEngineDamping * derived.omega) /
        kJCVehicleEngineInertia;
    next.engine_rpm += angular_accel * input.dt / kJCVehicleRpmToOmega;
    next.engine_rpm = clampf(next.engine_rpm, frame.rpm_min, frame.rpm_max);

    next.clutch_slip_rpm = derived.slip;
    next.clutch_transmitted_torque = derived.direction * derived.transmitted;

    result.state = next;
    return JCResult<JCVehicleEngineStepResult>::ok(std::move(result));
}

std::uint64_t jc_vehicle_engine_state_hash(std::uint64_t seed,
                                           const JCVehicleEngineState &state) noexcept {
    const auto mix = [](std::uint64_t value) {
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdull;
        value ^= value >> 33;
        value *= 0xc4ceb9fe1a85ec53ull;
        value ^= value >> 33;
        return value;
    };
    const auto mix_float = [&](std::uint64_t hash, float value) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return mix(hash ^ bits);
    };
    std::uint64_t hash = seed;
    hash = mix_float(hash, state.engine_rpm);
    hash = mix_float(hash, state.clutch_slip_rpm);
    hash = mix_float(hash, state.clutch_transmitted_torque);
    hash = mix(hash ^ static_cast<std::uint64_t>(static_cast<std::uint32_t>(state.current_gear)));
    return hash;
}

} // namespace just_godot
