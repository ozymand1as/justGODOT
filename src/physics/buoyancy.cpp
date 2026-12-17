// Step 9 (docs/next-steps.md): water, buoyancy, boats (M10) — pure-C++ math
// core. See src/physics/buoyancy.hpp for the full contract, the decoded
// formulas and the provenance labels.
//
// Pure logic: no Godot, no Jolt, no clock, no container iteration order.
// Every function is deterministic in its arguments alone; the step output
// carries a canonical FNV-1a hash for the determinism gates.

#include "physics/buoyancy.hpp"

#include <cmath>
#include <cstring>
#include <utility>

namespace just_godot {
namespace {

// Math constant used by the decoded sphere-cap formula (the guest's pi).
constexpr float kPi = 3.14159265358979323846f;

// Rudder curve table (DECODED, guest 0x8dadc0): breakpoints 0,4,8,12,16,20,
// 24,180 -> 0.16,0.456,0.746,0.968,1.144,1.12,0.8,0.8.
constexpr std::size_t kRudderCurvePoints = 8;
constexpr float kRudderCurveX[kRudderCurvePoints] = {0.0f,  4.0f,  8.0f,  12.0f,
                                                     16.0f, 20.0f, 24.0f, 180.0f};
constexpr float kRudderCurveY[kRudderCurvePoints] = {0.16f,  0.456f, 0.746f, 0.968f,
                                                     1.144f, 1.12f,  0.8f,   0.8f};

// Reads one little-endian float32 (guest x86 byte order, DECODED).
float read_f32(const unsigned char *bytes) noexcept {
    float value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

// True when every component of v is finite (NaN/Inf reject).
bool vec_finite(const JCVec3 &v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// Structured error helper: source "buoyancy", no byte stream for the pure
// math paths except the payload decoder (which passes the offset).
JCError make_error(JCErrorCode code, std::string reason, JCOffset offset = 0) noexcept {
    JCError error;
    error.code = code;
    error.source = "buoyancy";
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Right-handed rotation about +Y by `angle` (the guest Ry convention used by
// the rudder: x' = cos*x + sin*z, z' = -sin*x + cos*z).
JCVec3 rotate_y(const JCVec3 &a, float angle) noexcept {
    const float c = std::cos(angle);
    const float s = std::sin(angle);
    return JCVec3{c * a.x + s * a.z, a.y, -s * a.x + c * a.z};
}

// FNV-1a 64 offset basis and prime.
constexpr std::uint64_t kFnvBasis = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ULL;

// Mixes one float32 (bit pattern, little-endian byte order) into an FNV-1a
// state. Fixed byte order keeps the hash reproducible across the test runs.
void hash_mix_f64(std::uint64_t &state, float value) noexcept {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    for (std::uint32_t i = 0; i < 4; ++i) {
        state ^= static_cast<std::uint64_t>((bits >> (8 * i)) & 0xFFu);
        state *= kFnvPrime;
    }
}

// Mixes a vector into an FNV-1a state in fixed x,y,z order.
void hash_mix_vec(std::uint64_t &state, const JCVec3 &v) noexcept {
    hash_mix_f64(state, v.x);
    hash_mix_f64(state, v.y);
    hash_mix_f64(state, v.z);
}

} // namespace

JCBuoyancySphereCap jc_buoyancy_sphere_cap(float radius, float centre_y,
                                           float water_level) noexcept {
    JCBuoyancySphereCap cap;
    const float depth = centre_y - water_level;
    cap.depth = depth;

    const float full_volume = (4.0f / 3.0f) * kPi * radius * radius * radius;

    if (depth > radius) {
        // Sphere entirely above the water plane: no displacement, no area.
        return cap; // volume = area = 0
    }
    if (depth <= -radius) {
        // Sphere entirely submerged: full sphere volume, equator area.
        cap.volume = full_volume;
        cap.area = kPi * radius * radius;
        return cap;
    }
    // Partial: h is the height of the spherical cap cut by the water plane.
    const float h = radius - std::fabs(depth);
    const float cap_volume = kPi * h * h * (3.0f * radius - h) / 3.0f;
    cap.volume = depth >= 0.0f ? cap_volume : full_volume - cap_volume;
    const float d = radius - h; // == |depth|
    cap.area = radius * radius * std::acos(d / radius) - d * std::sqrt(2.0f * radius * h - h * h);
    return cap;
}

JCVec3 jc_buoyancy_drag(float area, float drag, float side_area, const JCVec3 &point_velocity,
                        const JCVec3 &axis) noexcept {
    // Skip drag when |v|^2 <= 1e-4 (0xA569A8). The `>` form also skips NaN.
    if (!(jc_length_sq(point_velocity) > kJCDragEpsilonSq))
        return JCVec3{};
    const float vn = jc_dot(point_velocity, axis);
    const JCVec3 vt = point_velocity - axis * vn;
    const float drag_n = -0.5f * area * drag * std::fabs(vn) * vn;
    const float vt_length = std::sqrt(jc_length_sq(vt));
    const float drag_t = -0.5f * area * drag * side_area * vt_length;
    return axis * drag_n + vt * drag_t;
}

JCResult<JCBuoyancyModel> jc_buoyancy_model_from_bytes(const void *payload,
                                                       std::size_t size) noexcept {
    if (payload == nullptr)
        return JCResult<JCBuoyancyModel>::err(
            make_error(JCErrorCode::invalid_argument, "null payload"));
    if (size < kJCPfxBoyancySpheresOffset)
        return JCResult<JCBuoyancyModel>::err(
            make_error(JCErrorCode::malformed, "span shorter than the 0x34 pfxBoyancy fixed part"));
    const std::size_t tail = size - kJCPfxBoyancySpheresOffset;
    if (tail % 16 != 0)
        return JCResult<JCBuoyancyModel>::err(
            make_error(JCErrorCode::malformed, "sphere centres not 16-byte vec4 spans past 0x34"));

    const unsigned char *bytes = static_cast<const unsigned char *>(payload);
    JCBuoyancyModel model;
    model.sphere_rad = read_f32(bytes + kJCPfxBoyancySphereRadOffset);
    model.boyancy = read_f32(bytes + kJCPfxBoyancyBoyancyOffset);
    model.drag = read_f32(bytes + kJCPfxBoyancyDragOffset);
    model.side_area = read_f32(bytes + kJCPfxBoyancySideAreaOffset);

    if (!std::isfinite(model.sphere_rad) || model.sphere_rad <= 0.0f)
        return JCResult<JCBuoyancyModel>::err(
            make_error(JCErrorCode::invalid_argument, "SphereRad must be > 0 and finite"));
    if (!std::isfinite(model.boyancy) || !std::isfinite(model.drag) ||
        !std::isfinite(model.side_area))
        return JCResult<JCBuoyancyModel>::err(
            make_error(JCErrorCode::invalid_argument, "Boyancy/Drag/SideArea must be finite"));

    const std::size_t count = tail / 16;
    model.sphere_centres.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const unsigned char *centre = bytes + kJCPfxBoyancySpheresOffset + i * 16;
        // Sphere `w` is padding, not radius (DECODED, section 7.5): skipped.
        const JCVec3 c{read_f32(centre), read_f32(centre + 4), read_f32(centre + 8)};
        if (!vec_finite(c))
            return JCResult<JCBuoyancyModel>::err(make_error(JCErrorCode::invalid_argument,
                                                             "sphere centre must be finite",
                                                             kJCPfxBoyancySpheresOffset + i * 16));
        model.sphere_centres.push_back(c);
    }
    return JCResult<JCBuoyancyModel>::ok(std::move(model));
}

JCResult<JCBuoyancyResult> jc_buoyancy_model_forces(const JCBuoyancyModel &model,
                                                    const JCBuoyancyStep &step) noexcept {
    if (!std::isfinite(model.sphere_rad) || model.sphere_rad <= 0.0f)
        return JCResult<JCBuoyancyResult>::err(
            make_error(JCErrorCode::invalid_argument, "model SphereRad must be > 0 and finite"));
    if (!std::isfinite(model.boyancy) || !std::isfinite(model.drag) ||
        !std::isfinite(model.side_area))
        return JCResult<JCBuoyancyResult>::err(
            make_error(JCErrorCode::invalid_argument, "Boyancy/Drag/SideArea must be finite"));
    if (step.sphere_centres_world.size() != model.sphere_centres.size() ||
        step.sphere_point_velocities.size() != model.sphere_centres.size())
        return JCResult<JCBuoyancyResult>::err(make_error(
            JCErrorCode::invalid_argument, "step centre/velocity count != sphere count"));
    if (!std::isfinite(step.water_level) || !vec_finite(step.local_z_axis_world))
        return JCResult<JCBuoyancyResult>::err(
            make_error(JCErrorCode::invalid_argument, "water_level/axis must be finite"));
    for (const JCVec3 &v : step.sphere_centres_world)
        if (!vec_finite(v))
            return JCResult<JCBuoyancyResult>::err(
                make_error(JCErrorCode::invalid_argument, "world sphere centre must be finite"));
    for (const JCVec3 &v : step.sphere_point_velocities)
        if (!vec_finite(v))
            return JCResult<JCBuoyancyResult>::err(
                make_error(JCErrorCode::invalid_argument, "sphere point velocity must be finite"));

    JCBuoyancyResult result;
    result.sphere_forces.resize(model.sphere_centres.size());

    // Plane gate (DECODED): strict water_level > transformed AABB min.y +
    // 0.15. Closed gate => no buoyancy this step, zero accumulator.
    if (!jc_buoyancy_plane_gate(step.water_level, model.aabb_min.y)) {
        result.gated = true;
        return JCResult<JCBuoyancyResult>::ok(std::move(result));
    }

    for (std::size_t i = 0; i < model.sphere_centres.size(); ++i) {
        const JCVec3 &centre = step.sphere_centres_world[i];
        const JCBuoyancySphereCap cap =
            jc_buoyancy_sphere_cap(model.sphere_rad, centre.y, step.water_level);
        const float lift = jc_buoyancy_lift(cap.volume, model.boyancy);
        // Lift points +Y; drag opposes the point velocity along/around the
        // body-local Z axis. Force applies at the sphere centre (DECODED).
        const JCVec3 force =
            JCVec3{0.0f, lift, 0.0f} + jc_buoyancy_drag(cap.area, model.drag, model.side_area,
                                                        step.sphere_point_velocities[i],
                                                        step.local_z_axis_world);
        result.sphere_forces[i] = force;
        result.total_force = result.total_force + force;
        result.sum_volume += cap.volume;
    }
    return JCResult<JCBuoyancyResult>::ok(std::move(result));
}

JCResult<JCDampingTailStepResult> jc_damping_tail_step(float volume_sum,
                                                       JCDampingTailState &state) noexcept {
    if (!std::isfinite(state.seed) || !std::isfinite(volume_sum) || !std::isfinite(state.damp_val))
        return JCResult<JCDampingTailStepResult>::err(
            make_error(JCErrorCode::invalid_argument, "seed/volume/dampVal must be finite"));
    if (state.seed < 0.0f || volume_sum < 0.0f || state.damp_val < 0.0f)
        return JCResult<JCDampingTailStepResult>::err(
            make_error(JCErrorCode::invalid_argument, "seed/volume/dampVal must be >= 0"));

    const float prev_damp_val = state.damp_val;
    const float damp_val = kJCWaterDensity * volume_sum * 1.1f + state.seed;
    if (!(damp_val > 0.0f))
        return JCResult<JCDampingTailStepResult>::err(
            make_error(JCErrorCode::invalid_argument, "dampVal must be > 0 (division domain)"));

    JCDampingTailStepResult result;
    result.damp_val = damp_val;
    const float ratio = prev_damp_val / damp_val;
    result.factor = ratio < 1.0f ? ratio : 1.0f; // min(1, prev/dampVal)
    result.next_inv_mass = 1.0f / damp_val;
    result.inv_inertia_scale = state.seed / damp_val;

    state.damp_val = damp_val; // guest state38 rewrite
    return JCResult<JCDampingTailStepResult>::ok(result);
}

float jc_rudder_curve(float x) noexcept {
    const float ax = std::fabs(x);
    if (ax >= kRudderCurveX[kRudderCurvePoints - 1])
        return kRudderCurveY[kRudderCurvePoints - 1]; // 0.8 plateau (NaN falls through to 0.16)
    float value = kRudderCurveY[0];
    for (std::size_t i = 0; i + 1 < kRudderCurvePoints; ++i) {
        if (ax <= kRudderCurveX[i + 1]) {
            const float t = (ax - kRudderCurveX[i]) / (kRudderCurveX[i + 1] - kRudderCurveX[i]);
            value = kRudderCurveY[i] + t * (kRudderCurveY[i + 1] - kRudderCurveY[i]);
            break;
        }
    }
    // Sign restored over |x|; curve(0) = 0.16 (zero deflection still steers).
    return x < 0.0f ? -value : value;
}

JCVec3 jc_boat_thrust(const JCBoatEngineDesc &engine, float throttle, const JCVec3 &body_right,
                      const JCVec3 &engine_axis_world, float force_scale,
                      float sum_volume) noexcept {
    // Zero throttle skips (exact); no clamp, no abs — negative is reverse.
    if (throttle == 0.0f)
        return JCVec3{};
    // Strict displacement gate on the SAME-STEP volume sum (DECODED).
    if (!(sum_volume > engine.displacement_limit))
        return JCVec3{};
    const JCVec3 axis = jc_cross(body_right, engine_axis_world);
    const float len_sq = jc_length_sq(axis);
    if (!(len_sq > 0.0f))
        return JCVec3{}; // degenerate cross: no direction (native guard)
    const JCVec3 direction = axis * (1.0f / std::sqrt(len_sq));
    return direction * (throttle * engine.max_acceleration * force_scale);
}

JCVec3 jc_boat_rudder(const JCBoatRudderInput &input) noexcept {
    const JCVec3 v = input.velocity_com + jc_cross(input.omega, input.rudder_offset);
    const float speed_sq = jc_length_sq(v);
    // Speed gate: only when |v| > 0.5 (strict; NaN rejects).
    if (!(speed_sq > 0.25f))
        return JCVec3{};
    // Entry upright gate: up.y > 0.85 (strict; NaN rejects).
    if (!(input.up.y > 0.85f))
        return JCVec3{};

    const float speed = std::sqrt(speed_sq);
    const JCVec3 u = v * (-1.0f / speed); // u = -normalize(v)
    const JCVec3 rot = rotate_y(input.right_native * -1.0f, -input.prop_angle);
    float dot = jc_dot(rot, u);
    dot = dot > 1.0f ? 1.0f : (dot < -1.0f ? -1.0f : dot); // clamp(rot.u, -1, 1)
    const JCVec3 dir_pre = rot - u * dot;
    const float dir_pre_sq = jc_length_sq(dir_pre);
    const JCVec3 dir = dir_pre_sq > 0.1f ? dir_pre * (1.0f / std::sqrt(dir_pre_sq)) : dir_pre;
    const float curve_arg = 57.29577951308232087680f * std::asin(dot); // degrees(asin(dot))
    const float magnitude =
        std::fmin(std::fabs(input.turn_force) * speed * speed, input.max_turn_force);
    const float curve = jc_rudder_curve(curve_arg);
    return dir * (curve * magnitude * input.force_scale);
}

JCVec3 jc_sea_vehicle_tail(const JCVec3 &velocity, float front_area, float drag,
                           float dt) noexcept {
    // J_tail = -dt * FrontArea * Drag * |v| * v (point-less).
    const float speed = std::sqrt(jc_length_sq(velocity));
    return velocity * (-dt * front_area * drag * speed);
}

JCResult<JCWaterStepOutput> jc_water_step(const JCBuoyancyModel &model,
                                          const JCWaterStepInput &input) noexcept {
    if (!std::isfinite(input.dt) || input.dt < 0.0f)
        return JCResult<JCWaterStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "dt must be finite and >= 0"));

    // 1. Boyancy: plane gate -> sphere cap -> lift -> drag; accumulates the
    //    same-step Sigma V the boat gate reads (DECODED dispatch).
    JCBuoyancyStep buoyancy_step = input.buoyancy;
    buoyancy_step.water_level = input.water_level;
    const auto forces = jc_buoyancy_model_forces(model, buoyancy_step);
    if (!forces.has_value())
        return JCResult<JCWaterStepOutput>::err(forces.error());

    // 2. Boat propulsion: thrust (same-step strict Sigma V gate), then the
    //    rudder (speed + upright gates).
    JCVec3 boat_force;
    if (input.engine != nullptr) {
        boat_force = boat_force + jc_boat_thrust(*input.engine, input.throttle, input.body_right,
                                                 input.engine_axis_world, input.force_scale,
                                                 forces.value().sum_volume);
        if (input.rudder != nullptr)
            boat_force = boat_force + jc_boat_rudder(*input.rudder);
    }

    // 3. Tail: SeaVehicle whole-body J_tail, point-less, post-boat.
    const JCVec3 tail_force =
        jc_sea_vehicle_tail(input.velocity, input.front_area, input.sea_drag, input.dt);

    // 4. Integrate: damping tail first (vy *= factor, no impulse), then the
    //    decoded integrate order (force, unscaled gravity, rate decay).
    JCDampingTailState damping = input.damping;
    const auto damping_step = jc_damping_tail_step(forces.value().sum_volume, damping);
    if (!damping_step.has_value())
        return JCResult<JCWaterStepOutput>::err(damping_step.error());

    JCVec3 velocity = input.velocity;
    velocity.y *= damping_step.value().factor;
    const JCVec3 total_force = forces.value().total_force + boat_force + tail_force;
    jc_integrate_linear(velocity, input.inv_mass, total_force, input.dt, input.gravity,
                        input.linear_rate);
    JCVec3 omega = input.omega;
    jc_integrate_angular(omega, input.dt, input.angular_rate);

    JCWaterStepOutput output;
    output.velocity = velocity;
    output.omega = omega;
    output.sum_volume = forces.value().sum_volume;
    output.damp_val = damping.damp_val;
    output.damping_factor = damping_step.value().factor;
    output.buoyancy_force = forces.value().total_force;
    output.boat_force = boat_force;
    output.tail_force = tail_force;

    // Canonical hash: fixed field order, float32 bit patterns, no clock and
    // no container iteration — reproducible bit-for-bit.
    std::uint64_t hash = kFnvBasis;
    hash_mix_vec(hash, output.velocity);
    hash_mix_vec(hash, output.omega);
    hash_mix_f64(hash, output.sum_volume);
    hash_mix_f64(hash, output.damp_val);
    hash_mix_f64(hash, output.damping_factor);
    hash_mix_vec(hash, output.buoyancy_force);
    hash_mix_vec(hash, output.boat_force);
    hash_mix_vec(hash, output.tail_force);
    output.hash = hash;

    return JCResult<JCWaterStepOutput>::ok(std::move(output));
}

} // namespace just_godot
