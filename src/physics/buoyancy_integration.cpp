// Floating-body integration (docs/playability-plan.md W8.1): the pure seam
// between the decoded pfxBoyancy math core and a rigid body's state. See
// src/physics/buoyancy_integration.hpp for the full contract, the decoded
// formulas and the provenance labels.
//
// Pure logic: no Godot, no Jolt, no clock, no container iteration order.

#include "physics/buoyancy_integration.hpp"

#include <cmath>
#include <cstring>
#include <utility>

namespace just_godot {
namespace {

// FNV-1a 64 offset basis and prime (the same canonical encoding rule as the
// core's step hash).
constexpr std::uint64_t kFnvBasis = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ULL;

void hash_mix_bytes(std::uint64_t &state, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const unsigned char *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        state ^= static_cast<std::uint64_t>(bytes[i]);
        state *= kFnvPrime;
    }
}

void hash_mix_f32(std::uint64_t &state, float value) noexcept {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const unsigned char bytes[4] = {static_cast<unsigned char>(bits & 0xFFu),
                                    static_cast<unsigned char>((bits >> 8) & 0xFFu),
                                    static_cast<unsigned char>((bits >> 16) & 0xFFu),
                                    static_cast<unsigned char>((bits >> 24) & 0xFFu)};
    hash_mix_bytes(state, bytes, sizeof(bytes));
}

void hash_mix_vec(std::uint64_t &state, const JCVec3 &v) noexcept {
    hash_mix_f32(state, v.x);
    hash_mix_f32(state, v.y);
    hash_mix_f32(state, v.z);
}

bool vec_finite(const JCVec3 &v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool quat_finite(const std::array<float, 4> &q) noexcept {
    return std::isfinite(q[0]) && std::isfinite(q[1]) && std::isfinite(q[2]) && std::isfinite(q[3]);
}

JCError make_error(JCErrorCode code, std::string reason) noexcept {
    JCError error;
    error.code = code;
    error.source = "buoyancy_integration";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// Normalizes a quaternion; a zero-length (or non-finite) quaternion rejects.
bool normalize_quat(std::array<float, 4> &q) noexcept {
    const float len_sq = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!(len_sq > 0.0f) || !std::isfinite(len_sq)) {
        return false;
    }
    const float inv = 1.0f / std::sqrt(len_sq);
    for (float &lane : q) {
        lane *= inv;
    }
    return quat_finite(q);
}

// The three world-space columns (body X/Y/Z axes) of the rotation matrix of
// a unit quaternion q = (x, y, z, w): R = [x_axis y_axis z_axis].
void quat_axes(const std::array<float, 4> &q, JCVec3 &x_axis, JCVec3 &y_axis,
               JCVec3 &z_axis) noexcept {
    const float x = q[0];
    const float y = q[1];
    const float z = q[2];
    const float w = q[3];
    x_axis = JCVec3{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + w * z), 2.0f * (x * z - w * y)};
    y_axis = JCVec3{2.0f * (x * y - w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + w * x)};
    z_axis = JCVec3{2.0f * (x * z + w * y), 2.0f * (y * z - w * x), 1.0f - 2.0f * (x * x + y * y)};
}

// World inverse inertia applied to a torque: M = R * diag(inv) * R^T is
// sum_j inv_j * outer(axis_j, axis_j), so M*t = sum_j inv_j *
// axis_j * dot(axis_j, t) (the axes are orthonormal for a unit quaternion).
JCVec3 inv_inertia_mul(const std::array<float, 3> &inv_diagonal,
                       const std::array<float, 4> &rotation, const JCVec3 &torque) noexcept {
    JCVec3 x_axis;
    JCVec3 y_axis;
    JCVec3 z_axis;
    quat_axes(rotation, x_axis, y_axis, z_axis);
    const JCVec3 axes[3] = {x_axis, y_axis, z_axis};
    JCVec3 out;
    for (int i = 0; i < 3; ++i) {
        out = out + axes[i] * (inv_diagonal[i] * jc_dot(axes[i], torque));
    }
    return out;
}

// Integrates one quaternion by the world angular velocity (NATIVE pose path):
// q += 0.5 * (w, 0) * q * dt, then normalize.
void integrate_quat(std::array<float, 4> &q, const JCVec3 &omega, float dt) noexcept {
    const float x = q[0];
    const float y = q[1];
    const float z = q[2];
    const float w = q[3];
    const float half_dt = 0.5f * dt;
    std::array<float, 4> next{x + half_dt * (omega.x * w + omega.y * z - omega.z * y),
                              y + half_dt * (-omega.x * z + omega.y * w + omega.z * x),
                              z + half_dt * (omega.x * y - omega.y * x + omega.z * w),
                              w + half_dt * (-omega.x * x - omega.y * y - omega.z * z)};
    (void)normalize_quat(next); // finite inputs keep it nonzero; guard in caller
    q = next;
}

bool engine_finite(const JCBoatEngineDesc &engine) noexcept {
    return vec_finite(engine.engine_pos) && vec_finite(engine.graphical_offset) &&
           vec_finite(engine.prop_offset) && vec_finite(engine.engine_axis) &&
           std::isfinite(engine.max_acceleration) && std::isfinite(engine.max_prop_angle) &&
           std::isfinite(engine.displacement_limit) && vec_finite(engine.rudder_position_cs) &&
           std::isfinite(engine.turn_force) && std::isfinite(engine.max_turn_force);
}

bool rudder_finite(const JCBoatRudderInput &rudder) noexcept {
    return vec_finite(rudder.velocity_com) && vec_finite(rudder.omega) &&
           vec_finite(rudder.rudder_offset) && std::isfinite(rudder.prop_angle) &&
           vec_finite(rudder.right_native) && vec_finite(rudder.up) &&
           std::isfinite(rudder.turn_force) && std::isfinite(rudder.max_turn_force) &&
           std::isfinite(rudder.force_scale);
}

} // namespace

JCVec3 jc_rotate_by_quaternion(const std::array<float, 4> &rotation, const JCVec3 &local) noexcept {
    JCVec3 x_axis;
    JCVec3 y_axis;
    JCVec3 z_axis;
    quat_axes(rotation, x_axis, y_axis, z_axis);
    return x_axis * local.x + y_axis * local.y + z_axis * local.z;
}

JCResult<JCFloatingBodyState>
jc_floating_body_state_init(const JCFloatingBodyModel &model, const JCVec3 &position,
                            const std::array<float, 4> &rotation) noexcept {
    if (!vec_finite(position) || !quat_finite(rotation)) {
        return JCResult<JCFloatingBodyState>::err(
            make_error(JCErrorCode::invalid_argument, "initial pose must be finite"));
    }
    std::array<float, 4> normalized = rotation;
    if (!normalize_quat(normalized)) {
        return JCResult<JCFloatingBodyState>::err(
            make_error(JCErrorCode::invalid_argument, "initial rotation is zero-length"));
    }
    if (!std::isfinite(model.mass) || !(model.mass > 0.0f)) {
        return JCResult<JCFloatingBodyState>::err(
            make_error(JCErrorCode::invalid_argument, "body mass must be > 0 and finite"));
    }
    JCFloatingBodyState state;
    state.position = position;
    state.rotation = normalized;
    // DECODED: seed = attach-time body mass; state38 starts at the seed.
    state.damping.seed = model.mass;
    state.damping.damp_val = model.mass;
    return JCResult<JCFloatingBodyState>::ok(state);
}

float jc_floating_body_sphere_aabb_min_y(const JCFloatingBodyModel &model,
                                         const JCFloatingBodyState &state) noexcept {
    if (model.buoyancy.sphere_centres.empty()) {
        return state.position.y;
    }
    float min_y = 0.0f;
    bool first = true;
    for (const JCVec3 &centre : model.buoyancy.sphere_centres) {
        const JCVec3 local{centre.x - model.center_of_mass[0], centre.y - model.center_of_mass[1],
                           centre.z - model.center_of_mass[2]};
        const JCVec3 world = state.position + jc_rotate_by_quaternion(state.rotation, local);
        if (first || world.y < min_y) {
            min_y = world.y;
            first = false;
        }
    }
    return min_y - model.buoyancy.sphere_rad;
}

JCResult<JCFloatingBodyStepOutput>
jc_floating_body_step(const JCFloatingBodyModel &model, const JCFloatingBodyState &state,
                      const JCFloatingBodyStepInput &input) noexcept {
    // --- validation (nothing mutates on rejection) --------------------------
    if (!std::isfinite(model.mass) || !(model.mass > 0.0f)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "body mass must be > 0 and finite"));
    }
    for (const float lane : model.inertia_diagonal) {
        if (!std::isfinite(lane) || !(lane > 0.0f)) {
            return JCResult<JCFloatingBodyStepOutput>::err(make_error(
                JCErrorCode::invalid_argument, "inertia diagonal lanes must be > 0 and finite"));
        }
    }
    for (const float lane : model.center_of_mass) {
        if (!std::isfinite(lane)) {
            return JCResult<JCFloatingBodyStepOutput>::err(
                make_error(JCErrorCode::invalid_argument, "center of mass must be finite"));
        }
    }
    if (!std::isfinite(model.linear_rate) || model.linear_rate < 0.0f ||
        !std::isfinite(model.angular_rate) || model.angular_rate < 0.0f) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "damping rates must be finite and >= 0"));
    }
    if (!vec_finite(state.position) || !quat_finite(state.rotation) ||
        !vec_finite(state.linear_velocity) || !vec_finite(state.angular_velocity) ||
        !std::isfinite(state.damping.seed) || !std::isfinite(state.damping.damp_val) ||
        state.damping.seed < 0.0f || state.damping.damp_val < 0.0f) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "body state must be finite"));
    }
    std::array<float, 4> rotation = state.rotation;
    if (!normalize_quat(rotation)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "body rotation is zero-length"));
    }
    if (!std::isfinite(input.water_level) || !std::isfinite(input.dt) || input.dt < 0.0f ||
        !vec_finite(input.gravity) || !std::isfinite(input.inv_mass) || input.inv_mass < 0.0f ||
        !vec_finite(input.body_right) || !vec_finite(input.engine_axis_world) ||
        !std::isfinite(input.throttle) || !std::isfinite(input.front_area) ||
        !std::isfinite(input.sea_drag) || !std::isfinite(input.force_scale)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "step input must be finite (dt >= 0)"));
    }
    if (input.aabb_min_y.has_value() && !std::isfinite(*input.aabb_min_y)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "aabb_min_y override must be finite"));
    }
    if (input.engine != nullptr && !engine_finite(*input.engine)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "boat engine description must be finite"));
    }
    if (input.rudder != nullptr && !rudder_finite(*input.rudder)) {
        return JCResult<JCFloatingBodyStepOutput>::err(
            make_error(JCErrorCode::invalid_argument, "rudder input must be finite"));
    }

    // --- 1. world sphere geometry -------------------------------------------
    JCVec3 x_axis;
    JCVec3 y_axis;
    JCVec3 z_axis;
    quat_axes(rotation, x_axis, y_axis, z_axis);
    const std::size_t sphere_count = model.buoyancy.sphere_centres.size();
    JCBuoyancyStep buoyancy_step;
    buoyancy_step.water_level = input.water_level;
    buoyancy_step.local_z_axis_world = z_axis;
    buoyancy_step.sphere_centres_world.reserve(sphere_count);
    buoyancy_step.sphere_point_velocities.reserve(sphere_count);
    for (const JCVec3 &centre : model.buoyancy.sphere_centres) {
        const JCVec3 local{centre.x - model.center_of_mass[0], centre.y - model.center_of_mass[1],
                           centre.z - model.center_of_mass[2]};
        const JCVec3 world = state.position + jc_rotate_by_quaternion(rotation, local);
        buoyancy_step.sphere_centres_world.push_back(world);
        // v_point = v_com + omega x r (DECODED).
        buoyancy_step.sphere_point_velocities.push_back(
            state.linear_velocity + jc_cross(state.angular_velocity, world - state.position));
    }

    // The plane gate reads the runtime transformed AABB min.y: the caller's
    // value when supplied, else the sphere-probe AABB (labelled native).
    JCBuoyancyModel forces_model = model.buoyancy;
    forces_model.aabb_min.y = input.aabb_min_y.has_value()
                                  ? *input.aabb_min_y
                                  : jc_floating_body_sphere_aabb_min_y(model, state);

    // --- 2. decoded linear dispatch (jc_water_step is the authority) -------
    JCWaterStepInput water_input;
    water_input.water_level = input.water_level;
    water_input.dt = input.dt;
    water_input.gravity = input.gravity;
    water_input.linear_rate = model.linear_rate;
    water_input.angular_rate = model.angular_rate;
    water_input.inv_mass = input.inv_mass;
    water_input.velocity = state.linear_velocity;
    water_input.omega = state.angular_velocity;
    water_input.buoyancy = buoyancy_step;
    water_input.damping = state.damping;
    water_input.engine = input.engine;
    water_input.throttle = input.throttle;
    water_input.body_right = input.body_right;
    water_input.engine_axis_world = input.engine_axis_world;
    water_input.rudder = input.rudder;
    water_input.front_area = input.front_area;
    water_input.sea_drag = input.sea_drag;
    water_input.force_scale = input.force_scale;
    const auto water = jc_water_step(forces_model, water_input);
    if (!water.has_value()) {
        return JCResult<JCFloatingBodyStepOutput>::err(water.error());
    }

    // --- 3. torque accumulation (NATIVE angular path) -----------------------
    // The force pass runs a second time for the per-sphere forces: jc_water_step
    // is kept exactly as decoded (it exposes only the total), and the pure
    // computation is identical, so the torque matches the applied forces.
    const auto forces = jc_buoyancy_model_forces(forces_model, buoyancy_step);
    if (!forces.has_value()) {
        return JCResult<JCFloatingBodyStepOutput>::err(forces.error());
    }
    JCVec3 torque;
    for (std::size_t i = 0; i < sphere_count; ++i) {
        const JCVec3 arm = buoyancy_step.sphere_centres_world[i] - state.position;
        torque = torque + jc_cross(arm, forces.value().sphere_forces[i]);
    }
    if (input.engine != nullptr) {
        const JCVec3 prop_local = jc_boat_prop_point(*input.engine);
        const JCVec3 prop_world{prop_local.x - model.center_of_mass[0],
                                prop_local.y - model.center_of_mass[1],
                                prop_local.z - model.center_of_mass[2]};
        const JCVec3 arm = jc_rotate_by_quaternion(rotation, prop_world);
        const JCVec3 thrust =
            jc_boat_thrust(*input.engine, input.throttle, input.body_right, input.engine_axis_world,
                           input.force_scale, water.value().sum_volume);
        torque = torque + jc_cross(arm, thrust);
        if (input.rudder != nullptr) {
            torque = torque + jc_cross(input.rudder->rudder_offset, jc_boat_rudder(*input.rudder));
        }
    }

    // --- 4. angular state: torque, then the decoded decay -------------------
    std::array<float, 3> inv_diagonal{1.0f / model.inertia_diagonal[0],
                                      1.0f / model.inertia_diagonal[1],
                                      1.0f / model.inertia_diagonal[2]};
    JCVec3 omega =
        state.angular_velocity + inv_inertia_mul(inv_diagonal, rotation, torque) * input.dt;
    jc_integrate_angular(omega, input.dt, model.angular_rate);

    // --- 5. pose integration (NATIVE; semi-implicit) ------------------------
    JCFloatingBodyState next = state;
    next.position = state.position + water.value().velocity * input.dt;
    next.rotation = rotation;
    integrate_quat(next.rotation, omega, input.dt);
    next.linear_velocity = water.value().velocity;
    next.angular_velocity = omega;
    next.damping.damp_val = water.value().damp_val;
    next.ticks = state.ticks + 1;

    // --- output + canonical hash -------------------------------------------
    JCFloatingBodyStepOutput output;
    output.state = next;
    output.sum_volume = water.value().sum_volume;
    output.damping_factor = water.value().damping_factor;
    output.damp_val = water.value().damp_val;
    output.next_inv_mass = 1.0f / water.value().damp_val;
    output.buoyancy_force = water.value().buoyancy_force;
    output.boat_force = water.value().boat_force;
    output.tail_force = water.value().tail_force;
    output.torque = torque;
    output.gated = forces.value().gated;

    // Fixed order: the decoded dispatch hash first, then the native additions.
    std::uint64_t hash = water.value().hash;
    hash_mix_vec(hash, output.torque);
    hash_mix_vec(hash, output.state.angular_velocity);
    hash_mix_f32(hash, output.state.rotation[0]);
    hash_mix_f32(hash, output.state.rotation[1]);
    hash_mix_f32(hash, output.state.rotation[2]);
    hash_mix_f32(hash, output.state.rotation[3]);
    hash_mix_vec(hash, output.state.position);
    hash_mix_bytes(hash, &output.gated, sizeof(output.gated));
    output.hash = hash;
    return JCResult<JCFloatingBodyStepOutput>::ok(std::move(output));
}

std::uint64_t jc_floating_body_state_hash(const JCFloatingBodyState &state) noexcept {
    std::uint64_t hash = kFnvBasis;
    hash_mix_vec(hash, state.position);
    for (const float lane : state.rotation) {
        hash_mix_f32(hash, lane);
    }
    hash_mix_vec(hash, state.linear_velocity);
    hash_mix_vec(hash, state.angular_velocity);
    hash_mix_f32(hash, state.damping.seed);
    hash_mix_f32(hash, state.damping.damp_val);
    hash_mix_bytes(hash, &state.ticks, sizeof(state.ticks));
    return hash;
}

} // namespace just_godot
