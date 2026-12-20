// W7.5 route follow loop (docs/playability-plan.md): the deterministic
// autopilot over a planned route polyline. Provenance: the controller is
// NATIVE, ported from the original project's drive loop
// (jcause/remaster/src/viewer_main.cpp drive_to / bot_update); the retry-tier
// and recovery-ladder constants are decoded (docs/decoding-reference.md
// section 7.13). Pure C++: no Godot, no Jolt, no file I/O, no wall clock.
#include "physics/route_follow.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace just_godot {

namespace {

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

std::uint64_t fnv_feed_u8(std::uint64_t hash, std::uint8_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u32(std::uint64_t hash, std::uint32_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_f32(std::uint64_t hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return fnv_feed_u32(hash, bits);
}

std::uint64_t fnv_feed_vec3(std::uint64_t hash, const std::array<float, 3> &value) noexcept {
    for (const float component : value) {
        hash = fnv_feed_f32(hash, component);
    }
    return hash;
}

float horizontal_distance(const std::array<float, 3> &a, const std::array<float, 3> &b) noexcept {
    const float dx = a[0] - b[0];
    const float dz = a[2] - b[2];
    return std::sqrt(dx * dx + dz * dz);
}

// Snaps the seek index to the nearest later waypoint when it is closer than
// the current one (the tier-2 skip). Returns the number of skipped points.
std::size_t snap_to_nearest_later(std::size_t waypoint, std::span<const std::array<float, 3>> route,
                                  const std::array<float, 3> &position) noexcept {
    if (route.empty() || waypoint + 1 >= route.size()) {
        return 0;
    }
    std::size_t best = waypoint;
    float best_distance = horizontal_distance(route[waypoint], position);
    for (std::size_t i = waypoint + 1; i < route.size(); ++i) {
        const float distance = horizontal_distance(route[i], position);
        if (distance < best_distance) {
            best_distance = distance;
            best = i;
        }
    }
    return best - waypoint;
}

} // namespace

float jc_route_wrap_angle(float angle) noexcept {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kTwoPi = 2.0f * kPi;
    while (angle > kPi) {
        angle -= kTwoPi;
    }
    while (angle <= -kPi) {
        angle += kTwoPi;
    }
    return angle;
}

void jc_route_follow_init(JCRouteFollowState &state, std::span<const std::array<float, 3>> route,
                          const JCRouteVehiclePose &pose, const JCRouteFollowConfig &config) {
    (void)config;
    state = JCRouteFollowState{};
    state.active = route.size() >= 2;
    state.progress_anchor = pose.position;
    state.recovery_climb = kJCRouteRecoveryClimbPrimary;
    state.trace_hash = kFnvOffsetBasis;
}

void jc_route_follow_replan(JCRouteFollowState &state, std::span<const std::array<float, 3>> route,
                            const JCRouteVehiclePose &pose) {
    state.waypoint = 0;
    state.reversing = false;
    state.reverse_remaining = 0.0f;
    state.replan_requested = false;
    state.progress_anchor = pose.position;
    state.progress_timer = 0.0f;
    ++state.replans;
    if (route.size() < 2) {
        state.completed = true;
        return;
    }
    state.active = true;
    state.completed = false;
}

JCRouteFollowOutput jc_route_follow_step(JCRouteFollowState &state,
                                         std::span<const std::array<float, 3>> route,
                                         const JCRouteVehiclePose &pose, float dt,
                                         const JCRouteFollowConfig &config) {
    JCRouteFollowOutput output;
    if (!state.active || state.completed || route.empty() || !(dt > 0.0f)) {
        return output;
    }
    ++state.ticks;

    // Seek: advance while the waypoint is within the arrival radius (the
    // reference update_seek 8 m rule), then the 6 m loop skip.
    while (state.waypoint + 1 < route.size() &&
           horizontal_distance(route[state.waypoint], pose.position) < config.arrive_radius) {
        ++state.waypoint;
    }
    if (state.waypoint + 1 < route.size() &&
        horizontal_distance(route[state.waypoint], pose.position) < config.skip_radius) {
        ++state.waypoint;
    }

    const std::array<float, 3> seek = route[state.waypoint];
    const float dx = seek[0] - pose.position[0];
    const float dz = seek[2] - pose.position[2];
    const float waypoint_distance = std::sqrt(dx * dx + dz * dz);
    const float goal_distance = horizontal_distance(route.back(), pose.position);
    state.waypoint_distance = waypoint_distance;
    state.goal_distance = goal_distance;

    // Completion: the last waypoint is within the goal radius.
    if (state.waypoint + 1 >= route.size() && goal_distance <= config.goal_radius) {
        state.completed = true;
        state.active = false;
        output.completed = true;
        output.input.brake = 1.0f;
        state.heading_error = 0.0f;
        state.target_speed = 0.0f;
        state.trace_hash = fnv_feed_u64(state.trace_hash, state.ticks);
        state.trace_hash = fnv_feed_u8(state.trace_hash, 1u); // completed
        state.trace_hash = fnv_feed_u64(state.trace_hash, state.waypoint);
        return output;
    }

    const float heading_error =
        waypoint_distance > 1.0e-3f ? jc_route_wrap_angle(std::atan2(dx, dz) - pose.yaw) : 0.0f;
    state.heading_error = heading_error;

    // Target speed: the handling tiers (17/9/4), the DOC slope caps and the
    // near-target approach slowdown.
    float target_speed = config.speed_forward;
    if (std::abs(heading_error) > config.heading_slow) {
        target_speed = config.speed_slow;
    } else if (std::abs(heading_error) > config.heading_medium) {
        target_speed = config.speed_medium;
    }
    if (pose.has_ground) {
        const float ahead_slope = (pose.ground_ahead - pose.ground_now) / config.slope_lookahead;
        if (ahead_slope > config.slope_climb_slow) {
            target_speed = std::min(target_speed, config.speed_climb_slow);
        } else if (ahead_slope > config.slope_climb_medium) {
            target_speed = std::min(target_speed, config.speed_climb_medium);
        } else if (ahead_slope < config.slope_descent) {
            target_speed = std::min(target_speed, config.speed_descent);
        }
    }
    if (goal_distance < config.approach_distance) {
        target_speed = std::min(target_speed, std::max(config.approach_min_speed,
                                                       goal_distance * config.approach_factor));
    }
    state.target_speed = target_speed;

    if (state.reversing) {
        // Reverse-and-retry: back out with counter-steer, extended while the
        // heading error stays above the decoded 0.35 rad threshold.
        output.input.throttle = -1.0f;
        output.input.steering = std::clamp(-heading_error * config.reverse_steer_gain, -1.0f, 1.0f);
        state.reverse_remaining -= dt;
        if (std::abs(heading_error) > config.heading_extend) {
            state.reverse_remaining = std::max(state.reverse_remaining, config.reverse_time);
        }
        if (state.reverse_remaining <= 0.0f) {
            state.reversing = false;
            state.reverse_remaining = 0.0f;
            // Skip tiers: one waypoint after the first tier, then the nearest
            // later waypoint.
            if (state.retries >= config.skip_after_retries && state.waypoint + 1 < route.size()) {
                ++state.waypoint;
                ++state.waypoint_skips;
            }
            if (state.retries >= 2 * config.skip_after_retries) {
                const std::size_t skipped =
                    snap_to_nearest_later(state.waypoint, route, pose.position);
                state.waypoint += skipped;
                state.waypoint_skips += static_cast<std::uint32_t>(skipped);
            }
            // Recovery ladder: the decoded 0.9 -> 0.6 climb, the 1.35
            // fallback once the re-plan budget is exhausted.
            state.recovery_climb = jc_route_recovery_climb(state.stuck_count);
            if (state.retries > config.max_recoveries) {
                state.recovery_exhausted = true;
                state.recovery_climb = kJCRouteRecoveryClimbFallback;
            }
            state.replan_requested = true;
            state.progress_anchor = pose.position;
            state.progress_timer = 0.0f;
        }
    } else {
        output.input.steering = std::clamp(heading_error * config.steer_gain, -1.0f, 1.0f);
        if (pose.forward_speed < target_speed) {
            output.input.throttle = 1.0f;
        } else if (pose.forward_speed > target_speed + config.brake_margin) {
            output.input.brake = config.brake;
        }
        // Stuck detection: no 2.5 m progress for 2 s at low speed starts the
        // reverse retry (never near the goal, never while reversing).
        if (horizontal_distance(pose.position, state.progress_anchor) > config.progress_distance) {
            state.progress_anchor = pose.position;
            state.progress_timer = 0.0f;
        } else {
            state.progress_timer += dt;
        }
        if (state.progress_timer > config.stuck_time &&
            std::abs(pose.forward_speed) < config.stuck_speed &&
            goal_distance > config.goal_radius + 4.0f) {
            state.reversing = true;
            state.reverse_remaining = config.reverse_time;
            ++state.retries;
            ++state.stuck_count;
            state.progress_anchor = pose.position;
            state.progress_timer = 0.0f;
        }
    }

    output.replan_requested = state.replan_requested;
    state.trace_hash = fnv_feed_u64(state.trace_hash, state.ticks);
    state.trace_hash = fnv_feed_u64(state.trace_hash, state.waypoint);
    state.trace_hash = fnv_feed_u8(state.trace_hash,
                                   static_cast<std::uint8_t>((state.reversing ? 1u : 0u) |
                                                             (state.replan_requested ? 2u : 0u) |
                                                             (state.recovery_exhausted ? 4u : 0u)));
    state.trace_hash = fnv_feed_vec3(state.trace_hash, pose.position);
    state.trace_hash = fnv_feed_f32(state.trace_hash, pose.yaw);
    state.trace_hash = fnv_feed_f32(state.trace_hash, pose.forward_speed);
    state.trace_hash = fnv_feed_f32(state.trace_hash, output.input.throttle);
    state.trace_hash = fnv_feed_f32(state.trace_hash, output.input.steering);
    state.trace_hash = fnv_feed_f32(state.trace_hash, output.input.brake);
    state.trace_hash = fnv_feed_u8(state.trace_hash, output.input.handbrake ? 1u : 0u);
    state.trace_hash = fnv_feed_f32(state.trace_hash, heading_error);
    state.trace_hash = fnv_feed_f32(state.trace_hash, target_speed);
    state.trace_hash = fnv_feed_u32(state.trace_hash, state.retries);
    state.trace_hash = fnv_feed_u32(state.trace_hash, state.waypoint_skips);
    state.trace_hash = fnv_feed_u32(state.trace_hash, state.stuck_count);
    state.trace_hash = fnv_feed_f32(state.trace_hash, state.recovery_climb);
    return output;
}

std::uint64_t jc_route_follow_state_hash(const JCRouteFollowState &state) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(
                                 (state.active ? 1u : 0u) | (state.completed ? 2u : 0u) |
                                 (state.reversing ? 4u : 0u) | (state.replan_requested ? 8u : 0u) |
                                 (state.recovery_exhausted ? 16u : 0u)));
    hash = fnv_feed_u64(hash, static_cast<std::uint64_t>(state.waypoint));
    hash = fnv_feed_u32(hash, state.retries);
    hash = fnv_feed_u32(hash, state.waypoint_skips);
    hash = fnv_feed_u32(hash, state.replans);
    hash = fnv_feed_u32(hash, state.stuck_count);
    hash = fnv_feed_f32(hash, state.reverse_remaining);
    hash = fnv_feed_f32(hash, state.recovery_climb);
    hash = fnv_feed_f32(hash, state.progress_timer);
    hash = fnv_feed_vec3(hash, state.progress_anchor);
    hash = fnv_feed_f32(hash, state.heading_error);
    hash = fnv_feed_f32(hash, state.target_speed);
    hash = fnv_feed_f32(hash, state.waypoint_distance);
    hash = fnv_feed_f32(hash, state.goal_distance);
    hash = fnv_feed_u64(hash, state.ticks);
    hash = fnv_feed_u64(hash, state.trace_hash);
    return hash;
}

} // namespace just_godot
