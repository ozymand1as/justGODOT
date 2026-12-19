#include "runtime/parachute.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace just_godot {
namespace {

// FNV-1a 64 offset basis / prime — the canonical hash encoding every seam in
// this repository uses (the same literals as game_session.cpp phase 11).
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

std::uint64_t fnv_feed(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u8(std::uint64_t hash, std::uint8_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_f32(std::uint64_t hash, float value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

constexpr float kPi = 3.14159265358979323846f;

JCError flight_error(JCErrorCode code, std::string reason) noexcept {
    JCError error;
    error.code = code;
    error.source = "parachute";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

float wrap_yaw(float yaw) noexcept {
    yaw = std::fmod(yaw + kPi, 2.0f * kPi);
    if (yaw < 0.0f) {
        yaw += 2.0f * kPi;
    }
    return yaw - kPi;
}

float smoothstep01(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The remaster's steer_toward: approach the target XZ velocity along the
// shortest path, at most `accel * dt` per tick (parachute.cpp verbatim).
void steer_toward(std::array<float, 3> &velocity, float target_x, float target_z, float accel,
                  float dt) noexcept {
    const float max_delta = accel * dt;
    const float dx = target_x - velocity[0];
    const float dz = target_z - velocity[2];
    const float distance = std::hypot(dx, dz);
    if (distance <= max_delta || distance <= 1e-8f) {
        velocity[0] = target_x;
        velocity[2] = target_z;
    } else {
        velocity[0] += dx * (max_delta / distance);
        velocity[2] += dz * (max_delta / distance);
    }
}

// One support candidate under the footprint: the terrain height (when the
// field samples it) and the water plane (when above the terrain). The
// remaster's static-proxy and dynamic-vehicle candidates are NOT ported (the
// local capsule API exposes no box-top query — parachute.hpp file comment);
// `vehicle` and `instance` therefore stay inert.
struct Support {
    bool has = false;
    float height = -std::numeric_limits<float>::infinity();
    bool water = false;
};

Support support_at(const JcFlightWorld &world, float x, float z) noexcept {
    Support support;
    if (world.collision != nullptr && world.collision->terrain() != nullptr) {
        const auto ground = jc_terrain_sample_bilinear(*world.collision->terrain(), x, z,
                                                       world.collision->terrain_slot());
        if (ground.has_value()) {
            support.has = true;
            support.height = ground.value();
        }
    }
    if (world.has_water && world.water_level > support.height) {
        support.has = true;
        support.height = world.water_level;
        support.water = true;
    }
    return support;
}

// Feet reference from the capsule centre (the config capsule dimensions;
// jc_capsule_cylinder_half_height + radius, the decoded section 7.10 rule).
float feet_offset(const JcFlightConfig &config) noexcept {
    return jc_capsule_cylinder_half_height(config.capsule_height, config.capsule_radius) +
           config.capsule_radius;
}

bool state_finite(const JCPlayerState &state) noexcept {
    for (const float value : state.position) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    for (const float value : state.velocity) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

bool config_finite(const JcFlightConfig &config) noexcept {
    return std::isfinite(config.gravity) && std::isfinite(config.terminal_speed) &&
           std::isfinite(config.freefall_steer_speed) && std::isfinite(config.freefall_accel) &&
           std::isfinite(config.auto_deploy_altitude) && std::isfinite(config.deploy_seconds) &&
           std::isfinite(config.canopy_descent) && std::isfinite(config.canopy_brake_descent) &&
           std::isfinite(config.canopy_forward) && std::isfinite(config.canopy_side) &&
           std::isfinite(config.canopy_brake_forward) && std::isfinite(config.canopy_accel) &&
           std::isfinite(config.landing_seconds) && std::isfinite(config.guidance_freefall_speed) &&
           std::isfinite(config.guidance_canopy_forward) && std::isfinite(config.capsule_radius) &&
           std::isfinite(config.capsule_height);
}

} // namespace

const char *jc_flight_phase_name(JcFlightPhase phase) noexcept {
    switch (phase) {
    case JcFlightPhase::Grounded:
        return "ground";
    case JcFlightPhase::Freefall:
        return "freefall";
    case JcFlightPhase::Deploying:
        return "deploying";
    case JcFlightPhase::Gliding:
        return "gliding";
    case JcFlightPhase::Landing:
        return "landing";
    }
    return "ground";
}

void jc_flight_start_freefall(JCPlayerState &player, JcFlightState &state,
                              const std::array<float, 3> &center, bool auto_deploy) noexcept {
    player.position = center;
    player.velocity = {0.0f, 0.0f, 0.0f};
    player.grounded = false;
    state = {};
    state.phase = JcFlightPhase::Freefall;
    state.auto_deploy = auto_deploy;
    state.phase_time = 0.0f;
    state.air_time = 0.0f;
    state.canopy_open = 0.0f;
}

bool jc_flight_deploy(JcFlightState &state) noexcept {
    if (state.phase != JcFlightPhase::Freefall) {
        return false;
    }
    state.phase = JcFlightPhase::Deploying;
    state.phase_time = 0.0f;
    state.canopy_deployed = true;
    state.deploy_altitude = state.altitude_agl;
    return true;
}

JCResult<JcFlightStepResult> jc_flight_step(JCPlayerState &player, JcFlightState &state,
                                            const JCInputFrame &input, const JcFlightWorld &world,
                                            const JcFlightConfig &config, float dt) noexcept {
    JcFlightStepResult result;

    // Validation BEFORE any mutation (the capsule-controller contract; the
    // remaster clamps non-finite dt instead — documented deviation).
    if (!state_finite(player)) {
        return JCResult<JcFlightStepResult>::err(flight_error(
            JCErrorCode::invalid_argument, "flight player state has a non-finite component"));
    }
    if (!std::isfinite(dt)) {
        return JCResult<JcFlightStepResult>::err(
            flight_error(JCErrorCode::invalid_argument, "flight step dt is non-finite"));
    }
    if (!config_finite(config)) {
        return JCResult<JcFlightStepResult>::err(flight_error(
            JCErrorCode::invalid_argument, "flight config has a non-finite component"));
    }
    if (world.has_water && !std::isfinite(world.water_level)) {
        return JCResult<JcFlightStepResult>::err(
            flight_error(JCErrorCode::invalid_argument, "flight water level is non-finite"));
    }
    if (world.has_landing_target) {
        for (const float value : world.landing_target) {
            if (!std::isfinite(value)) {
                return JCResult<JcFlightStepResult>::err(
                    flight_error(JCErrorCode::invalid_argument,
                                 "flight landing target has a non-finite component"));
            }
        }
    }

    if (state.phase == JcFlightPhase::Grounded) {
        return JCResult<JcFlightStepResult>::ok(result);
    }
    if (dt < 0.0f) {
        dt = 0.0f;
    }
    dt = std::min(dt, kJcFlightMaxDt);
    if (dt <= 0.0f) {
        return JCResult<JcFlightStepResult>::ok(result);
    }

    state.steps += 1;
    state.phase_time += dt;
    state.air_time += dt;

    // Flight-owned look state (JCPlayerState carries none): the quantized
    // look axes decode to [-1, 1] and scale by the native per-tick knob.
    state.yaw =
        wrap_yaw(state.yaw + static_cast<float>(input.look_yaw) / 127.0f * kJcFlightLookPerUnit);
    state.pitch = std::clamp(state.pitch + static_cast<float>(input.look_pitch) / 127.0f *
                                               kJcFlightLookPerUnit,
                             -kJcFlightMaxPitch, kJcFlightMaxPitch);

    const float feet = feet_offset(config);

    if (state.phase == JcFlightPhase::Landing) {
        player.velocity = {0.0f, 0.0f, 0.0f};
        player.grounded = true;
        if (state.phase_time >= config.landing_seconds) {
            state.phase = JcFlightPhase::Grounded;
        }
        return JCResult<JcFlightStepResult>::ok(result);
    }

    // Altitude uses the highest support under the player (terrain, water).
    // This is the same number shown by the HUD. Feet space.
    const float reference_y = player.position[1] - feet;
    const Support before = support_at(world, player.position[0], player.position[2]);
    state.altitude_agl = before.has ? std::max(0.0f, reference_y - before.height) : reference_y;
    result.altitude_agl = state.altitude_agl;

    // Steering. The frame carries world XZ axes (move_x = +x, move_z = +z);
    // the remaster's input is player-relative forward/strafe. Project the
    // decoded world wish onto the flight yaw axes, clamp each to [-1, 1] and
    // renormalize — the remaster's input composition (native mapping of the
    // local frame vocabulary, labelled).
    const float sin_yaw = std::sin(state.yaw);
    const float cos_yaw = std::cos(state.yaw);
    const std::array<float, 3> forward_axis{sin_yaw, 0.0f, cos_yaw};
    const std::array<float, 3> right_axis{cos_yaw, 0.0f, -sin_yaw};
    const float move_x = static_cast<float>(input.move_x) / 127.0f;
    const float move_z = static_cast<float>(input.move_z) / 127.0f;
    const float wish_forward = move_z * forward_axis[2] + move_x * forward_axis[0];
    const float wish_strafe = move_z * right_axis[2] + move_x * right_axis[0];
    const float wish_forward_c = std::clamp(wish_forward, -1.0f, 1.0f);
    const float wish_strafe_c = std::clamp(wish_strafe, -1.0f, 1.0f);
    std::array<float, 3> wish{forward_axis[0] * wish_forward_c + right_axis[0] * wish_strafe_c,
                              0.0f,
                              forward_axis[2] * wish_forward_c + right_axis[2] * wish_strafe_c};
    const float wish_len = std::hypot(wish[0], wish[2]);
    if (wish_len > 1.0f) {
        wish[0] /= wish_len;
        wish[2] /= wish_len;
    }

    state.turn = 0;
    if (wish_strafe_c > 0.2f) {
        state.turn = 1;
    } else if (wish_strafe_c < -0.2f) {
        state.turn = -1;
    }
    state.braking = false;
    state.guided = false;

    // Decoded landing guidance. It replaces the input heading only while a
    // target is supplied, so the manual controller is untouched when no
    // decoded landing point exists. The assist speeds are labelled native
    // values (jcause N11.0; parachute.hpp guidance fields).
    std::array<float, 3> steer = wish;
    if (world.has_landing_target) {
        const float target_dx = world.landing_target[0] - player.position[0];
        const float target_dz = world.landing_target[2] - player.position[2];
        const float target_distance = std::hypot(target_dx, target_dz);
        if (target_distance > 1.0f) {
            steer = {target_dx / target_distance, 0.0f, target_dz / target_distance};
            state.guided = true;
            result.guided = true;
        }
    }
    const float freefall_speed =
        state.guided ? config.guidance_freefall_speed : config.freefall_steer_speed;
    const float canopy_forward =
        state.guided ? config.guidance_canopy_forward : config.canopy_forward;

    float target_x = 0.0f;
    float target_z = 0.0f;
    float vertical_target = -config.terminal_speed;
    float accel = config.freefall_accel;

    switch (state.phase) {
    case JcFlightPhase::Freefall:
        if (state.auto_deploy && state.altitude_agl <= config.auto_deploy_altitude &&
            state.altitude_agl > 0.0f) {
            (void)jc_flight_deploy(state);
            state.phase_time = 0.0f;
            state.canopy_open = 0.0f;
            vertical_target = -config.canopy_descent;
            accel = config.canopy_accel;
            target_x = steer[0] * canopy_forward * 0.2f;
            target_z = steer[2] * canopy_forward * 0.2f;
            break;
        }
        target_x = steer[0] * freefall_speed;
        target_z = steer[2] * freefall_speed;
        state.freefall_seconds += dt;
        break;
    case JcFlightPhase::Deploying: {
        const float open = smoothstep01(state.phase_time / std::max(config.deploy_seconds, 1e-4f));
        state.canopy_open = open;
        vertical_target = -config.canopy_descent;
        accel = config.canopy_accel;
        target_x = steer[0] * canopy_forward * open;
        target_z = steer[2] * canopy_forward * open;
        if (state.phase_time >= config.deploy_seconds) {
            state.phase = JcFlightPhase::Gliding;
            state.phase_time = 0.0f;
            state.canopy_open = 1.0f;
        }
        break;
    }
    case JcFlightPhase::Gliding:
        state.braking = wish_forward_c < -0.1f;
        if (state.braking) {
            vertical_target = -config.canopy_brake_descent;
            target_x = steer[0] * config.canopy_brake_forward;
            target_z = steer[2] * config.canopy_brake_forward;
        } else {
            vertical_target = -config.canopy_descent;
            target_x = steer[0] * canopy_forward;
            target_z = steer[2] * canopy_forward;
        }
        accel = config.canopy_accel;
        state.glide_seconds += dt;
        break;
    case JcFlightPhase::Landing:
    case JcFlightPhase::Grounded:
        break;
    }

    // Freefall keeps the gravity-integrated vertical velocity; the drag term
    // is the linear air resistance that gives terminal_speed its meaning.
    // Both canopy phases pull the velocity toward their descent target
    // (parachute.cpp verbatim).
    if (state.phase == JcFlightPhase::Freefall) {
        const float drag = config.gravity / config.terminal_speed;
        player.velocity[1] += (-config.gravity - drag * player.velocity[1]) * dt;
        if (player.velocity[1] < -config.terminal_speed) {
            player.velocity[1] = -config.terminal_speed;
        }
    } else if (state.phase == JcFlightPhase::Deploying || state.phase == JcFlightPhase::Gliding) {
        const float blend = std::min(1.0f, 8.0f * dt);
        player.velocity[1] += (vertical_target - player.velocity[1]) * blend;
    }

    steer_toward(player.velocity, target_x, target_z, accel, dt);

    // Horizontal move: direct integration. The remaster substeps a capsule
    // push-out against static proxies here; with the unported box path
    // (parachute.hpp file comment) there is nothing to resolve against, so
    // wall_contacts stays inert and the motion is exact.
    player.position[0] += player.velocity[0] * dt;
    player.position[2] += player.velocity[2] * dt;

    const float new_feet = reference_y + player.velocity[1] * dt;
    player.position[1] = new_feet + feet;

    const Support support = support_at(world, player.position[0], player.position[2]);
    if (support.has && player.velocity[1] <= 0.0f && new_feet <= support.height &&
        (support.water || reference_y >= support.height - kJcFlightLandingTouch)) {
        player.position[1] = support.height + feet;
        player.velocity = {0.0f, 0.0f, 0.0f};
        player.grounded = true;
        state.phase = JcFlightPhase::Landing;
        state.phase_time = 0.0f;
        state.landed = true;
        state.landed_on_water = support.water;
        state.landing_position = {player.position[0], support.height, player.position[2]};
        state.altitude_agl = 0.0f;
        ++state.ground_contacts;
        result.landed = true;
        result.on_water = support.water;
        result.landing_position = state.landing_position;
        result.altitude_agl = 0.0f;
    }

    return JCResult<JcFlightStepResult>::ok(result);
}

bool jc_flight_state_equal(const JcFlightState &a, const JcFlightState &b) noexcept {
    return a.phase == b.phase && a.auto_deploy == b.auto_deploy &&
           a.canopy_deployed == b.canopy_deployed && a.landed == b.landed &&
           a.landed_on_water == b.landed_on_water && a.yaw == b.yaw && a.pitch == b.pitch &&
           a.phase_time == b.phase_time && a.air_time == b.air_time &&
           a.canopy_open == b.canopy_open && a.altitude_agl == b.altitude_agl &&
           a.deploy_altitude == b.deploy_altitude && a.freefall_seconds == b.freefall_seconds &&
           a.glide_seconds == b.glide_seconds && a.turn == b.turn && a.braking == b.braking &&
           a.guided == b.guided && a.landing_position == b.landing_position &&
           a.wall_contacts == b.wall_contacts && a.ground_contacts == b.ground_contacts &&
           a.steps == b.steps;
}

std::uint64_t jc_flight_state_hash(const JcFlightState &state) noexcept {
    // Fixed field order — no map iteration, no clock.
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(state.phase));
    hash = fnv_feed_u8(hash, state.auto_deploy ? 1u : 0u);
    hash = fnv_feed_u8(hash, state.canopy_deployed ? 1u : 0u);
    hash = fnv_feed_u8(hash, state.landed ? 1u : 0u);
    hash = fnv_feed_u8(hash, state.landed_on_water ? 1u : 0u);
    hash = fnv_feed_f32(hash, state.yaw);
    hash = fnv_feed_f32(hash, state.pitch);
    hash = fnv_feed_f32(hash, state.phase_time);
    hash = fnv_feed_f32(hash, state.air_time);
    hash = fnv_feed_f32(hash, state.canopy_open);
    hash = fnv_feed_f32(hash, state.altitude_agl);
    hash = fnv_feed_f32(hash, state.deploy_altitude);
    hash = fnv_feed_f32(hash, state.freefall_seconds);
    hash = fnv_feed_f32(hash, state.glide_seconds);
    hash = fnv_feed_u64(hash, static_cast<std::uint64_t>(static_cast<std::int32_t>(state.turn)));
    hash = fnv_feed_u8(hash, state.braking ? 1u : 0u);
    hash = fnv_feed_u8(hash, state.guided ? 1u : 0u);
    for (const float value : state.landing_position) {
        hash = fnv_feed_f32(hash, value);
    }
    hash = fnv_feed_u64(hash, state.wall_contacts);
    hash = fnv_feed_u64(hash, state.ground_contacts);
    hash = fnv_feed_u64(hash, state.steps);
    return hash;
}

} // namespace just_godot
