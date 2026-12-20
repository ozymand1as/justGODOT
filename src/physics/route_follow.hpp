#pragma once

#include "physics/route_planner.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// W7.5 (docs/playability-plan.md): the vehicle ROUTE FOLLOW loop that turns a
// planned polyline (JCRoutePlan.points or a decoded `.rds` road route) into
// drive inputs while the player mans a gunner seat.
//
// Provenance: the AUTOPILOT CONTROLLER is NATIVE, ported from the original
// project's drive loop (jcause/remaster/src/viewer_main.cpp drive_to /
// bot_update): waypoint seek radii, steering gains, speed tiers, stuck
// detection, reverse-and-retry and the near-target slowdown. The numeric
// handling profile (17/9/4 m/s) is documented in
// docs/decoding-reference.md section 7.13 for the hashed Sheldon MV. The
// RETRY TIERS and the RECOVERY LADDER constants are decoded (section 7.13:
// "goal disc -> zero-inflation half-cell -> nearest reachable closed cell
// plus exact goal"; "Primary climb 0.9, after four stucks 0.6, fallback
// 1.35"); their application in this loop is a native policy and labelled as
// such. The stuck-reverse heading-extension threshold 0.35 is decoded
// (section 7.13: "stuck reverse extends while heading error > 0.35").
//
// Determinism: pure functions over value state; fixed dt supplied by the
// caller (the session's 1/120 s); no wall clock, no randomness, no
// container iteration. The per-tick trace hash folds the pose, the
// generated input, the waypoint and the retry/recovery counters, so two
// identical runs produce bit-identical traces.
// ---------------------------------------------------------------------------

// --- Controller configuration ------------------------------------------------
// Every value is labelled: REF = the reference drive loop (native controller
// policy), DOC = docs/decoding-reference.md section 7.13 (decoded constants).
struct JCRouteFollowConfig {
    // Waypoint seek (REF update_seek 8 m / loop 6 m).
    float arrive_radius = 8.0f;
    float skip_radius = 6.0f;
    // Final acceptance radius around the last waypoint (REF radius + 2).
    float goal_radius = 2.0f;
    // Steering gains (REF forward 1.6, reverse 1.2).
    float steer_gain = 1.6f;
    float reverse_steer_gain = 1.2f;
    // Speed tiers by heading error (DOC section 7.13 handling profile: the
    // hashed Sheldon MV keeps the native 17/9/4 m/s caps; REF thresholds).
    float heading_medium = 0.3f;
    float heading_slow = 0.7f;
    float speed_forward = 17.0f;
    float speed_medium = 9.0f;
    float speed_slow = 4.0f;
    // Slope pacing (DOC: slope caps 0.60 -> 5 m/s and 0.38 -> 7 m/s; the
    // descent cap is REF native, 11 m/s).
    float slope_lookahead = 12.0f;
    float slope_climb_slow = 0.60f;
    float slope_climb_medium = 0.38f;
    float slope_descent = -0.90f;
    float speed_climb_slow = 5.0f;
    float speed_climb_medium = 7.0f;
    float speed_descent = 11.0f;
    // Near-target slowdown (REF: within 45 m, target = max(3, distance*0.35)).
    float approach_distance = 45.0f;
    float approach_factor = 0.35f;
    float approach_min_speed = 3.0f;
    // Brake policy (REF: brake 0.8 when above target + 2 m/s).
    float brake = 0.8f;
    float brake_margin = 2.0f;
    // Stuck detection / reverse retry (REF: 2.5 m progress anchor, 2 s timer,
    // 1.5 m/s speed gate, 1.1 s reverse).
    float progress_distance = 2.5f;
    float stuck_time = 2.0f;
    float stuck_speed = 1.5f;
    float reverse_time = 1.1f;
    // DOC: reverse extends while the heading error exceeds 0.35 rad.
    float heading_extend = 0.35f;
    // Re-plan budget (REF recoveries <= 4).
    std::uint32_t max_recoveries = 4;
    // Waypoint skip tiers: after this many reverse retries skip the current
    // waypoint; after twice as many snap to the nearest later waypoint.
    std::uint32_t skip_after_retries = 2;
};

// One fixed-tick pose sample of the driven vehicle (chassis COM frame).
struct JCRouteVehiclePose {
    std::array<float, 3> position{};
    // Heading where forward = (sin yaw, 0, cos yaw).
    float yaw = 0.0f;
    // Signed speed along forward (m/s).
    float forward_speed = 0.0f;
    // Optional ground samples for the slope pacing; ignored when false.
    bool has_ground = false;
    float ground_now = 0.0f;
    float ground_ahead = 0.0f;
};

// The drive input the autopilot produces (mirrors the physics bridge's
// JCPhysicsVehicleInput without depending on Jolt).
struct JCRouteDriveInput {
    float throttle = 0.0f;
    float steering = 0.0f;
    float brake = 0.0f;
    bool handbrake = false;

    friend bool operator==(const JCRouteDriveInput &lhs, const JCRouteDriveInput &rhs) noexcept {
        return lhs.throttle == rhs.throttle && lhs.steering == rhs.steering &&
               lhs.brake == rhs.brake && lhs.handbrake == rhs.handbrake;
    }
};

// The follower state carried across fixed ticks. Value state: copyable,
// replay-safe, hashed by jc_route_follow_state_hash.
struct JCRouteFollowState {
    bool active = false;
    bool completed = false;
    // Index of the waypoint being sought (the route polyline index).
    std::size_t waypoint = 0;
    // Reverse retries (the reference `recoveries`), waypoint skips and the
    // re-plan requests the session serviced.
    std::uint32_t retries = 0;
    std::uint32_t waypoint_skips = 0;
    std::uint32_t replans = 0;
    std::uint32_t stuck_count = 0;
    // Reverse-and-retry window and the pending re-plan request.
    bool reversing = false;
    float reverse_remaining = 0.0f;
    bool replan_requested = false;
    bool recovery_exhausted = false;
    // DOC recovery climb ladder applied by the next re-plan.
    float recovery_climb = kJCRouteRecoveryClimbPrimary;
    // Progress anchor for the stuck detector.
    float progress_timer = 0.0f;
    std::array<float, 3> progress_anchor{};
    // Last step read-outs (presentation/snapshot).
    float heading_error = 0.0f;
    float target_speed = 0.0f;
    float waypoint_distance = 0.0f;
    float goal_distance = 0.0f;
    std::uint64_t ticks = 0;
    // FNV-1a over every fixed-tick record (deterministic trace).
    std::uint64_t trace_hash = 0;
};

// One follower step read-out.
struct JCRouteFollowOutput {
    JCRouteDriveInput input{};
    bool completed = false;
    bool replan_requested = false;
};

// Initializes a follower over `route` at `pose`: active when the route has at
// least two points, waypoint 0, the progress anchor at the pose, the decoded
// primary recovery climb and a seeded trace hash. `state` is overwritten
// (counters included). Pure.
void jc_route_follow_init(JCRouteFollowState &state, std::span<const std::array<float, 3>> route,
                          const JCRouteVehiclePose &pose, const JCRouteFollowConfig &config = {});

// Re-initializes the follower after a re-plan: the polyline and waypoint
// reset, but the retry/stuck/recovery counters and the trace hash continue
// (the recovery ladder spans re-plans). Increments `replans` and clears the
// pending request/reverse window. Pure.
void jc_route_follow_replan(JCRouteFollowState &state, std::span<const std::array<float, 3>> route,
                            const JCRouteVehiclePose &pose);

// Advances the follower one fixed tick over `route`:
//  - advances the seek waypoint through the 8 m / 6 m radii;
//  - computes the heading error and the steering sign (forward: +error*1.6,
//    reverse: -error*1.2; +1 = right, the native convention);
//  - picks the target speed (heading tiers 17/9/4, DOC slope caps 5/7 plus
//    the native 11 m/s descent cap, near-target slowdown) and the
//    throttle/brake;
//  - detects a stuck vehicle (2.5 m anchor, 2 s, |speed| < 1.5) and starts a
//    1.1 s reverse retry extended while |heading error| > 0.35;
//  - on a finished retry requests a re-plan and applies the skip tiers
//    (skip one waypoint after 2 retries, snap to the nearest later waypoint
//    after 4) and the recovery climb ladder (0.9, 0.6 after four stucks, the
//    1.35 fallback once the re-plan budget is exhausted);
//  - marks completion when the last waypoint is within the goal radius;
//  - folds one record into the trace hash.
// `dt` is the fixed step (the session's 1/120 s). Pure over (state, route,
// pose, config, dt); no clock.
JCRouteFollowOutput jc_route_follow_step(JCRouteFollowState &state,
                                         std::span<const std::array<float, 3>> route,
                                         const JCRouteVehiclePose &pose, float dt,
                                         const JCRouteFollowConfig &config = {});

// Canonical hash of the follower state in fixed field order (flags, waypoint,
// counters, recovery ladder, read-outs, tick and trace hash). Pure.
[[nodiscard]] std::uint64_t jc_route_follow_state_hash(const JCRouteFollowState &state) noexcept;

// Wraps an angle into (-pi, pi]. Shared by the follower and its callers.
[[nodiscard]] float jc_route_wrap_angle(float angle) noexcept;

} // namespace just_godot
