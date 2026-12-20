// Vehicle route follow tests (docs/playability-plan.md W7.5): the
// deterministic autopilot over a planned polyline (route_follow.hpp) and the
// session wiring (route start/stop, autopilot input independent of the
// player's seat, snapshot/hash) plus the opt-in A1M1 road-route corpus trace.
//
// Facts pinned (docs/decoding-reference.md section 7.13): the handling tiers
// 17/9/4 m/s, the slope caps 0.60 -> 5 m/s and 0.38 -> 7 m/s, the recovery
// climb ladder 0.9 / 0.6 after four stucks / 1.35 fallback and the 0.35 rad
// reverse heading extension. The controller numbers (seek radii, gains,
// stuck timer, reverse window) are the reference drive loop (native policy).
//
// Synthetic in-memory missions, a hand-built vehicle seat table and the
// session terrain plan only; the A1M1 corpus case is opt-in via JC_GAME_ROOT
// and reads the installation read-only.
#include "runtime/game_session.hpp"

#include "archive/archive_reader.hpp"
#include "assets/rds_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "physics/route_follow.hpp"
#include "physics/route_planner.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

constexpr float kDt = 1.0f / 120.0f;

using Point = std::array<float, 3>;

std::vector<Point> straight_route(std::size_t count, float spacing, const Point &origin = {}) {
    std::vector<Point> route;
    route.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        // Along +Z so the natural follower heading (yaw 0) is straight ahead.
        route.push_back({origin[0], origin[1], origin[2] + spacing * static_cast<float>(i)});
    }
    return route;
}

JCRouteVehiclePose pose_at(const Point &position, float yaw = 0.0f, float speed = 0.0f) {
    JCRouteVehiclePose pose;
    pose.position = position;
    pose.yaw = yaw;
    pose.forward_speed = speed;
    return pose;
}

// Runs the follower while a simple kinematic car follows the seek point:
// speed approaches the follower's target speed, the yaw turns at the
// steering rate and the position integrates forward. Deterministic.
struct KinematicRun {
    JCRouteFollowState follow;
    Point position{};
    float yaw = 0.0f;
    float speed = 0.0f;
    bool completed = false;
    std::uint64_t ticks = 0;
};

KinematicRun run_kinematic(std::span<const Point> route, std::size_t max_ticks) {
    KinematicRun run;
    run.position = route.front();
    const float dx = route[1][0] - route[0][0];
    const float dz = route[1][2] - route[0][2];
    run.yaw = std::atan2(dx, dz);
    jc_route_follow_init(run.follow, route, pose_at(run.position, run.yaw));
    for (std::size_t tick = 0; tick < max_ticks; ++tick) {
        const JCRouteVehiclePose pose = pose_at(run.position, run.yaw, run.speed);
        const JCRouteFollowOutput output =
            jc_route_follow_step(run.follow, route, pose, kDt, JCRouteFollowConfig{});
        // First-order speed and yaw response (labelled test model).
        run.speed += (output.input.throttle * 17.0f - run.speed) * 0.05f;
        if (output.input.brake > 0.0f) {
            run.speed = std::max(0.0f, run.speed - output.input.brake * 0.2f);
        }
        run.yaw += output.input.steering * 0.6f * kDt;
        run.position[0] += std::sin(run.yaw) * run.speed * kDt;
        run.position[2] += std::cos(run.yaw) * run.speed * kDt;
        ++run.ticks;
        if (output.completed) {
            run.completed = true;
            break;
        }
    }
    return run;
}

// --- session fixtures --------------------------------------------------------

std::unique_ptr<JCGameSession> create_session() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    return std::move(made.value());
}

std::unique_ptr<JCGameSession> create_playing_session() {
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

JcVehicleSeat driver_seat() {
    JcVehicleSeat seat;
    seat.kind = JcVehicleSeatKind::Driver;
    seat.decoded = true;
    seat.matrix = {-1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, -0.4f, 0.63f, -0.44f};
    seat.translation = {-0.4f, 0.63f, -0.44f};
    seat.yaw = 0.0f;
    return seat;
}

JcVehicleSeat gunner_seat() {
    JcVehicleSeat seat;
    seat.kind = JcVehicleSeatKind::Gunner;
    seat.decoded = true;
    seat.matrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.3f, 2.3f, 1.05f};
    seat.translation = {0.3f, 2.3f, 1.05f};
    seat.yaw = 0.0f;
    seat.gun_available = true;
    seat.has_gun_limits = true;
    seat.gun_min_pitch = -0.37f;
    seat.gun_max_pitch = 0.90f;
    seat.gun_min_yaw = -0.95f;
    seat.gun_max_yaw = 0.95f;
    seat.gun_pitch_rate = kJCVehicleNativeGunPitchRate;
    seat.gun_yaw_rate = kJCVehicleNativeGunYawRate;
    seat.gunner_clip = "using_mtd_gun.anim";
    seat.pelvis_local = {0.0f, 0.49f, 0.0f};
    return seat;
}

JcVehicleSeatTable seat_table() {
    JcVehicleSeatTable table;
    table.seats.push_back(driver_seat());
    table.seats.push_back(gunner_seat());
    return table;
}

// Registers one vehicle actor at `position` with the identity basis (the
// mission convention: forward = +X, mount yaw pi/2) and the two-seat table.
SpawnIndex register_vehicle(JCGameSession &session, const Point &position) {
    ActorDefinition definition;
    definition.spawn_index = 0;
    definition.kind = ActorKind::vehicle;
    definition.prototype_reference = "synthetic.ee";
    definition.transform.authored = true;
    definition.transform.values = {1.0f, 0.0f, 0.0f, 0.0f,        1.0f,        0.0f,
                                   0.0f, 0.0f, 1.0f, position[0], position[1], position[2]};
    const auto handle = session.entity_registry().register_actor(definition);
    REQUIRE(handle.has_value());
    REQUIRE(session.entity_registry().set_actor_vehicle_seats(0, seat_table()).has_value());
    return handle.value().spawn_index;
}

JcWeaponRecord mounted_m60_row() {
    JcWeaponRecord row;
    row.id = 5;
    row.object_name = "weapon_4";
    row.name = "Mounted M60";
    row.weapon_type = 4;
    row.anim_type = 2;
    row.damage_ai = 40.0f;
    row.damage_player = 100.0f;
    row.range = 75.0f;
    row.fire_interval = 0.075f;
    row.magazine = -1;
    row.unlimited_ammo = true;
    row.pellets = 1;
    row.bullet_type = 4;
    row.accuracy_ai = 1.0f;
    row.accuracy_player = 1.0f;
    row.sound_fire_id = 11;
    return row;
}

void attach_ground(JCPhysicsWorld &world) {
    JCPhysicsBodyDesc ground;
    ground.shape = JCPhysicsShapeKind::box;
    ground.motion = JCPhysicsMotionKind::static_;
    ground.box_half_extents = {128.0f, 0.5f, 128.0f};
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.friction = 0.8f;
    REQUIRE(world.add_body(ground).has_value());
}

TerrainHeightfield flat_field(std::uint16_t sample = 0) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

JCInputFrame frame_with_actions(std::uint32_t actions = 0) {
    JCInputFrame frame;
    frame.actions = actions;
    return frame;
}

MissionObject make_objective_with_marker(std::size_t index, const std::string &add_token,
                                         const Point &marker) {
    MissionObject object;
    object.root_index = index;
    object.class_name = std::string("CObjective");
    MissionObjectiveFields fields;
    fields.objective_key = "route_obj";
    fields.add_tokens = {add_token};
    object.objective = std::move(fields);
    object.marker = MissionVec3{marker[0], marker[1], marker[2]};
    return object;
}

MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}

MissionToken make_token(std::string text) {
    MissionToken token;
    token.text = std::move(text);
    token.origin = "test";
    return token;
}

} // namespace

// --- pure follower -----------------------------------------------------------

TEST_CASE("route follower seeks every waypoint and completes a straight route", "[vehicle_route]") {
    const std::vector<Point> route = straight_route(8, 12.0f);
    const KinematicRun run = run_kinematic(route, 4000);
    CHECK(run.completed);
    CHECK(run.follow.completed);
    CHECK_FALSE(run.follow.active);
    CHECK(run.follow.waypoint + 1 == route.size());
    CHECK(run.follow.ticks > 0);
    CHECK(run.follow.trace_hash != 0xcbf29ce484222325ull);
}

TEST_CASE("route follower steering sign follows the heading error", "[vehicle_route]") {
    JCRouteFollowState state;
    // Target to the right (+X while facing +Z): positive error -> positive
    // steering (the native +1 = right convention).
    const std::vector<Point> right{{0.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 6.0f}, {20.0f, 0.0f, 12.0f}};
    jc_route_follow_init(state, right, pose_at({0.0f, 0.0f, 0.0f}, 0.0f));
    JCRouteFollowOutput output =
        jc_route_follow_step(state, right, pose_at({0.0f, 0.0f, 0.0f}, 0.0f), kDt);
    CHECK(output.input.steering > 0.0f);
    CHECK(state.heading_error > 0.0f);

    // Mirror: target to the left -> negative steering.
    const std::vector<Point> left{{0.0f, 0.0f, 0.0f}, {-10.0f, 0.0f, 6.0f}, {-20.0f, 0.0f, 12.0f}};
    jc_route_follow_init(state, left, pose_at({0.0f, 0.0f, 0.0f}, 0.0f));
    output = jc_route_follow_step(state, left, pose_at({0.0f, 0.0f, 0.0f}, 0.0f), kDt);
    CHECK(output.input.steering < 0.0f);
    CHECK(state.heading_error < 0.0f);
}

TEST_CASE("route follower speed control uses the handling tiers and approach cap",
          "[vehicle_route]") {
    const std::vector<Point> route = straight_route(6, 20.0f);
    JCRouteFollowState state;
    jc_route_follow_init(state, route, pose_at({0.0f, 0.0f, 0.0f}));
    // Straight ahead, stationary: full throttle at the 17 m/s cap.
    JCRouteFollowOutput output =
        jc_route_follow_step(state, route, pose_at({0.0f, 0.0f, 0.0f}, 0.0f, 0.0f), kDt);
    CHECK(output.input.throttle == Approx(1.0f));
    CHECK(state.target_speed == Approx(17.0f));
    // Above the cap: brake.
    output = jc_route_follow_step(state, route, pose_at({0.0f, 0.0f, 0.0f}, 0.0f, 20.0f), kDt);
    CHECK(output.input.brake == Approx(0.8f));
    // Large heading error: the 4 m/s slow tier.
    const std::vector<Point> behind{{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -20.0f}, {0.0f, 0.0f, -40.0f}};
    jc_route_follow_init(state, behind, pose_at({0.0f, 0.0f, 0.0f}, 0.0f));
    output = jc_route_follow_step(state, behind, pose_at({0.0f, 0.0f, 0.0f}, 0.0f), kDt);
    CHECK(state.target_speed == Approx(4.0f));
    // Medium heading error: 9 m/s (the goal stays beyond the approach cap).
    const std::vector<Point> diagonal{{0.0f, 0.0f, 0.0f},
                                      {8.0f, 0.0f, 20.0f},
                                      {16.0f, 0.0f, 40.0f},
                                      {24.0f, 0.0f, 60.0f},
                                      {32.0f, 0.0f, 80.0f}};
    jc_route_follow_init(state, diagonal, pose_at({0.0f, 0.0f, 0.0f}, 0.0f));
    output = jc_route_follow_step(state, diagonal, pose_at({0.0f, 0.0f, 0.0f}, 0.0f), kDt);
    CHECK(state.target_speed == Approx(9.0f));
    // Near the goal: the approach cap max(3, distance*0.35).
    const std::vector<Point> short_route{{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 10.0f}};
    jc_route_follow_init(state, short_route, pose_at({0.0f, 0.0f, 0.0f}));
    output = jc_route_follow_step(state, short_route, pose_at({0.0f, 0.0f, 0.0f}, 0.0f), kDt);
    CHECK(state.target_speed == Approx(3.5f));
    // DOC slope caps: a steep climb ahead limits to 5 m/s, a moderate one 7.
    JCRouteVehiclePose slope = pose_at({0.0f, 0.0f, 0.0f}, 0.0f);
    slope.has_ground = true;
    slope.ground_now = 0.0f;
    slope.ground_ahead = 12.0f * 0.7f;
    output = jc_route_follow_step(state, route, slope, kDt);
    CHECK(state.target_speed == Approx(5.0f));
    slope.ground_ahead = 12.0f * 0.5f;
    output = jc_route_follow_step(state, route, slope, kDt);
    CHECK(state.target_speed == Approx(7.0f));
}

TEST_CASE("route follower detects a stuck vehicle and reverses before retrying",
          "[vehicle_route]") {
    const std::vector<Point> route = straight_route(20, 10.0f);
    JCRouteFollowState state;
    const JCRouteVehiclePose stuck = pose_at({0.0f, 0.0f, 0.0f}, 0.0f, 0.0f);
    jc_route_follow_init(state, route, stuck);
    // 2 s of no progress at zero speed starts the reverse retry.
    for (int tick = 0; tick < 240; ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    CHECK_FALSE(state.reversing);
    (void)jc_route_follow_step(state, route, stuck, kDt);
    CHECK(state.reversing);
    CHECK(state.retries == 1);
    CHECK(state.stuck_count == 1);
    // The reverse input is negative throttle with counter-steer: the heading
    // error is negative (yaw 0.2 turns right of the +Z target), so the
    // reverse steer is positive (the reference -error*1.2 rule).
    const JCRouteFollowOutput reverse =
        jc_route_follow_step(state, route, pose_at({0.0f, 0.0f, 0.0f}, 0.2f, 0.0f), kDt);
    CHECK(reverse.input.throttle == Approx(-1.0f));
    CHECK(state.heading_error < 0.0f);
    CHECK(reverse.input.steering == Approx(0.24f).margin(1e-5f));
    // The 1.1 s window ends (heading error below 0.35 keeps it unextended)
    // and the retry requests a re-plan.
    for (int tick = 0; tick < 140; ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    CHECK_FALSE(state.reversing);
    CHECK(state.replan_requested);
    CHECK(state.retries == 1);
}

TEST_CASE("route follower extends the reverse while the heading error stays large",
          "[vehicle_route]") {
    const std::vector<Point> route = straight_route(20, 10.0f);
    JCRouteFollowState state;
    // Facing away from the route: |heading error| is pi > 0.35 on every
    // reverse tick, so the window keeps extending.
    const JCRouteVehiclePose stuck = pose_at({0.0f, 0.0f, 0.0f}, 3.14159f, 0.0f);
    jc_route_follow_init(state, route, stuck);
    for (int tick = 0; tick < 260; ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    REQUIRE(state.reversing);
    for (int tick = 0; tick < 400; ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    CHECK(state.reversing); // never expired while the error stayed large
    CHECK(state.retries == 1);
}

TEST_CASE("route follower skip tiers advance waypoints after repeated retries", "[vehicle_route]") {
    const std::vector<Point> route = straight_route(40, 10.0f);
    JCRouteFollowState state;
    const JCRouteVehiclePose stuck = pose_at({0.0f, 0.0f, 0.0f}, 0.0f, 0.0f);
    jc_route_follow_init(state, route, stuck);
    // Drive the stuck/retry cycle until the skip tiers have fired (the tier
    // applies when a reverse window ENDS, so wait for it).
    for (int tick = 0; tick < 1200 && (state.retries < 2 || state.reversing); ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    REQUIRE(state.retries >= 2);
    const std::size_t waypoint_after_retries = state.waypoint;
    CHECK(state.waypoint_skips >= 1);
    CHECK(waypoint_after_retries >= 1);
    for (int tick = 0; tick < 1400 && (state.retries < 4 || state.reversing); ++tick) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    REQUIRE(state.retries >= 4);
    CHECK(state.waypoint_skips >= 2);
}

TEST_CASE("route follower recovery ladder climbs 0.9 -> 0.6 -> 1.35", "[vehicle_route]") {
    const std::vector<Point> route = straight_route(60, 10.0f);
    JCRouteFollowState state;
    const JCRouteVehiclePose stuck = pose_at({0.0f, 0.0f, 0.0f}, 0.0f, 0.0f);
    jc_route_follow_init(state, route, stuck);
    CHECK(state.recovery_climb == Approx(kJCRouteRecoveryClimbPrimary));
    while (state.stuck_count < 3) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    CHECK(state.recovery_climb == Approx(kJCRouteRecoveryClimbPrimary));
    while (state.stuck_count < 4) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    // The fourth stuck ends its reverse with the lowered 0.6 climb.
    while (state.reversing) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    CHECK(state.recovery_climb == Approx(kJCRouteRecoveryClimbAfterStucks));
    while (state.stuck_count < 5) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    while (state.reversing) {
        (void)jc_route_follow_step(state, route, stuck, kDt);
    }
    // Beyond the re-plan budget the 1.35 fallback is the last resort.
    CHECK(state.recovery_exhausted);
    CHECK(state.recovery_climb == Approx(kJCRouteRecoveryClimbFallback));
}

TEST_CASE("route follower trace is deterministic and state-hashed", "[vehicle_route]") {
    const std::vector<Point> route = straight_route(10, 14.0f);
    const auto run = [&route]() {
        JCRouteFollowState state;
        jc_route_follow_init(state, route, pose_at({0.0f, 0.0f, 0.0f}));
        float z = 0.0f;
        for (int tick = 0; tick < 300; ++tick) {
            z += 0.1f;
            (void)jc_route_follow_step(state, route, pose_at({0.0f, 0.0f, z}, 0.05f, 5.0f), kDt);
        }
        return std::pair<std::uint64_t, std::uint64_t>{state.trace_hash,
                                                       jc_route_follow_state_hash(state)};
    };
    const auto first = run();
    const auto second = run();
    CHECK(first.first == second.first);
    CHECK(first.second == second.second);
    CHECK(first.first != 0xcbf29ce484222325ull);

    JCRouteFollowState a;
    JCRouteFollowState b;
    jc_route_follow_init(a, route, pose_at({0.0f, 0.0f, 0.0f}));
    jc_route_follow_init(b, route, pose_at({0.0f, 0.0f, 0.0f}));
    CHECK(jc_route_follow_state_hash(a) == jc_route_follow_state_hash(b));
    b.waypoint = 3;
    CHECK(jc_route_follow_state_hash(a) != jc_route_follow_state_hash(b));
}

// --- session wiring ----------------------------------------------------------

TEST_CASE("game session: route autopilot drives while the player mans the gun",
          "[vehicle_route][game_session]") {
    JCPhysicsWorld world;
    attach_ground(world);
    auto session = create_playing_session();
    session->attach_physics_world(&world);
    const SpawnIndex vehicle = register_vehicle(*session, {0.0f, 0.0f, 0.0f});
    JcWeaponTable table;
    table.weapons.push_back(mounted_m60_row());
    table.source = "synthetic";
    session->attach_weapon_table(&table);

    // The player mans the GUNNER seat: the W7.3 manual drive loop is inert,
    // yet the route autopilot must drive the vehicle.
    REQUIRE(session->enter_vehicle_seat(vehicle, 1).has_value());
    REQUIRE(session->vehicle_mount()->seat_data.kind == JcVehicleSeatKind::Gunner);
    const std::vector<Point> route{{0.0f, 0.0f, 0.0f}, {40.0f, 0.0f, 0.0f}, {80.0f, 0.0f, 0.0f}};
    REQUIRE(session->start_vehicle_route(vehicle, route).has_value());
    REQUIRE(session->vehicle_route() != nullptr);
    REQUIRE(session->vehicle_route()->active);

    const std::uint64_t trace_before = session->vehicle_route()->follow.trace_hash;
    for (int tick = 0; tick < 600; ++tick) {
        REQUIRE(session->step(frame_with_actions(kJCInputActionAttack)).has_value());
    }
    // The gun fired while the route drove.
    CHECK(session->vehicle_mount()->gun.shots > 0);
    // The chassis exists and advanced along +X.
    const JCVehiclePhysicsState *physics = session->vehicle_physics_state(vehicle);
    REQUIRE(physics != nullptr);
    CHECK(physics->active);
    CHECK(physics->position[0] > 0.5f);
    // The route advanced and its trace grew deterministically.
    CHECK(session->vehicle_route()->follow.waypoint >= 1);
    CHECK(session->vehicle_route()->follow.trace_hash != trace_before);
    const JCGameSnapshot &snapshot = session->current_snapshot();
    CHECK(snapshot.vehicle_route.active);
    CHECK(snapshot.vehicle_route.vehicle == vehicle);
    CHECK(snapshot.vehicle_route.waypoints == route.size());
    CHECK(snapshot.vehicle_route.trace_hash == session->vehicle_route()->follow.trace_hash);
    CHECK(snapshot.vehicle_route.state_hash == session->vehicle_route()->state_hash());

    // Stop: the autopilot releases the vehicle (state stays readable).
    session->stop_vehicle_route();
    CHECK_FALSE(session->vehicle_route()->active);
}

TEST_CASE("game session: planned route uses the native planner and repeats bit-exact",
          "[vehicle_route][game_session]") {
    const auto run = []() {
        JCPhysicsWorld world;
        attach_ground(world);
        auto session = create_playing_session();
        session->attach_physics_world(&world);
        const TerrainHeightfield field = flat_field();
        auto plan = jc_build_terrain_plan(field, {});
        REQUIRE(plan.has_value());
        REQUIRE(session->attach_terrain(plan.value()).has_value());
        const SpawnIndex vehicle = register_vehicle(*session, {0.0f, 0.0f, 0.0f});
        // A static box forces the planner off the direct segment.
        JCStaticBoxDesc box;
        box.center = {20.0f, 1.0f, 0.0f};
        box.half_extents = {4.0f, 3.0f, 10.0f};
        REQUIRE(session->add_static_box(box).has_value());
        REQUIRE(session->start_vehicle_route_to(vehicle, {60.0f, 0.0f, 0.0f}).has_value());
        REQUIRE(session->vehicle_route() != nullptr);
        REQUIRE(session->vehicle_route()->plan.ok);
        for (int tick = 0; tick < 240; ++tick) {
            REQUIRE(session->step(frame_with_actions(0)).has_value());
        }
        return std::pair<std::uint64_t, std::uint64_t>{session->vehicle_route()->follow.trace_hash,
                                                       session->state_hash()};
    };
    const auto first = run();
    const auto second = run();
    CHECK(first.first == second.first);
    CHECK(first.second == second.second);
}

TEST_CASE("game session: manning the gun starts the route at the objective and "
          "completion feeds the VM",
          "[vehicle_route][game_session]") {
    JCPhysicsWorld world;
    attach_ground(world);
    auto session = create_session();
    session->attach_physics_world(&world);
    const TerrainHeightfield field = flat_field();
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    REQUIRE(session->attach_terrain(plan.value()).has_value());
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session
                ->start_mission(make_definition(
                    {make_objective_with_marker(0, "add_route_obj", {40.0f, 0.0f, 0.0f}),
                     make_objective_with_marker(1, "add_route_obj_2", {80.0f, 0.0f, 0.0f})}))
                .has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->process_token(make_token("add_route_obj")).has_value());
    REQUIRE(session->mission()->current_objective().has_value());
    const SpawnIndex vehicle = register_vehicle(*session, {0.0f, 0.0f, 0.0f});
    session->set_vehicle_route_completion_token("route_complete_test_token");

    // Entering the gunner seat and stepping is the native route-start
    // mapping (the objective marker 40 m out starts the autopilot).
    REQUIRE(session->enter_vehicle_seat(vehicle, 1).has_value());
    REQUIRE(session->step(frame_with_actions(0)).has_value());
    REQUIRE(session->vehicle_route() != nullptr);
    REQUIRE(session->vehicle_route()->active);
    CHECK(session->vehicle_route()->objective_index.has_value());
    CHECK(session->vehicle_route()->goal[0] == Approx(40.0f));

    // A new current objective restarts the route at its marker.
    for (int tick = 0; tick < 10; ++tick) {
        REQUIRE(session->step(frame_with_actions(0)).has_value());
    }
    REQUIRE(session->process_token(make_token("add_route_obj_2")).has_value());
    REQUIRE(session->step(frame_with_actions(0)).has_value());
    REQUIRE(session->vehicle_route()->active);
    CHECK(session->vehicle_route()->objective_index == std::size_t{1});
    CHECK(session->vehicle_route()->goal[0] == Approx(80.0f));

    // Drive until the route completes (the 80 m goal).
    for (int tick = 0; tick < 4800 && session->vehicle_route()->active; ++tick) {
        REQUIRE(session->step(frame_with_actions(0)).has_value());
    }
    REQUIRE_FALSE(session->vehicle_route()->active);
    CHECK(session->vehicle_route()->completed);
    CHECK(session->vehicle_route()->completions == 1);
    // The completion token reached the mission VM (no mission object handles
    // it, so the VM retains it in the unhandled report).
    const MissionUnhandledReport &report = session->mission()->unhandled_report();
    bool found = false;
    for (const MissionUnhandledToken &token : report.tokens) {
        found = found || token.token.text == "route_complete_test_token";
    }
    CHECK(found);

    // Exiting the seat ends any route the gunner mount started.
    REQUIRE(session->exit_vehicle_seat().has_value());
    CHECK_FALSE(session->vehicle_route()->active);
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) --------

TEST_CASE("corpus: the A1M1 road route follows deterministically", "[vehicle_route][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    if (!reader) {
        INFO("skipped: no readable archive directory under " << dir.string());
        return;
    }
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.rds");
    if (matches.empty()) {
        INFO("skipped: a1m1_mission.rds not present in this installation");
        return;
    }
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload.has_value());
    auto roads = jc_parse_rds_file(payload.value(), matches.front().name);
    REQUIRE(roads.has_value());

    // The same decoded A1M1 endpoints as the route planner corpus gate.
    const Point start{14291.4f, 120.3f, -14405.4f};
    const Point goal{12239.5f, 117.9f, -13739.1f};
    const auto road_route = jc_plan_road_route(start, goal, roads.value(), JCRouteRoadConfig{});
    REQUIRE(road_route.has_value());
    REQUIRE(road_route.value().ok);
    REQUIRE(road_route.value().points.size() >= 100);

    // Follow the real road polyline with the deterministic kinematic model.
    const KinematicRun first = run_kinematic(road_route.value().points, 200000);
    const KinematicRun second = run_kinematic(road_route.value().points, 200000);
    CHECK(first.completed);
    CHECK(first.follow.trace_hash == second.follow.trace_hash);
    CHECK(first.follow.waypoint == second.follow.waypoint);
    CHECK(jc_route_follow_state_hash(first.follow) == jc_route_follow_state_hash(second.follow));
}

TEST_CASE("corpus: the A1M1 sheldons_car to roadblock route plans over the road graph",
          "[vehicle_route][corpus]") {
    // Opt-in corpus gate: the installation is read-only throughout. Pins the
    // real A1M1 leg the autopilot serves: the decoded heightfield
    // (GlobalHeights.raw), the mission road graph (a1m1_mission.rds), the
    // sheldons_car spawn translation and the 3_a objective marker. The plan
    // is the NATIVE planner's output (never an original patrol graph); the
    // road source means the decoded `.rds` splines served the pair.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    if (!reader) {
        INFO("skipped: no readable archive directory under " << dir.string());
        return;
    }
    const auto heights_record = reader.value().find_record(kTerrainGlobalHeightsRecordId);
    if (!heights_record.has_value()) {
        INFO("skipped: GlobalHeights.raw not present in this installation");
        return;
    }
    auto heights_payload = reader.value().read_payload(heights_record.value());
    REQUIRE(heights_payload.has_value());
    auto field = jc_parse_global_heights(heights_payload.value());
    REQUIRE(field.has_value());

    const std::vector<SarcMatch> rds_matches = reader.value().find_entries("a1m1_mission.rds");
    const std::vector<SarcMatch> bl_matches = reader.value().find_entries("a1m1_mission.bl");
    if (rds_matches.empty() || bl_matches.empty()) {
        INFO("skipped: A1M1 mission data not present in this installation");
        return;
    }
    auto rds_payload =
        reader.value().read_entry(rds_matches.front().record, rds_matches.front().name);
    REQUIRE(rds_payload.has_value());
    auto roads = jc_parse_rds_file(rds_payload.value(), rds_matches.front().name);
    REQUIRE(roads.has_value());
    auto bl_payload = reader.value().read_entry(bl_matches.front().record, bl_matches.front().name);
    REQUIRE(bl_payload.has_value());
    auto definition = jc_parse_mission(bl_payload.value(), "a1m1_mission.bl");
    REQUIRE(definition.has_value());

    std::optional<Point> car_spawn;
    std::optional<Point> roadblock_marker;
    for (const MissionObject &object : definition.value().objects) {
        if (!car_spawn.has_value() && object.display.has_value() &&
            object.display.value() == "sheldons_car" && object.transform.has_value()) {
            car_spawn = Point{object.transform->values[9], object.transform->values[10],
                              object.transform->values[11]};
        }
        if (!roadblock_marker.has_value() && object.objective.has_value() &&
            object.objective->objective_key.has_value() &&
            object.objective->objective_key.value() == "objective_m01_3_a" &&
            object.marker.has_value()) {
            roadblock_marker = Point{object.marker->x, object.marker->y, object.marker->z};
        }
    }
    REQUIRE(car_spawn.has_value());
    REQUIRE(roadblock_marker.has_value());

    const auto plan = jc_plan_vehicle_route_with_retries(
        field.value(), TerrainSourceSlot::Planner, car_spawn.value(), roadblock_marker.value(), {},
        &roads.value(), JCRoutePlannerConfig{}, JCRouteRetryPolicy{});
    REQUIRE(plan.has_value());
    REQUIRE(plan.value().ok);
    CHECK(plan.value().source == "road");
    CHECK(plan.value().retry_tier == 0);
    CHECK(plan.value().points.size() >= 100);
    CHECK(plan.value().road_length > 4000.0f);
    CHECK(plan.value().length > plan.value().road_length);
    INFO("A1M1 car->roadblock route: points="
         << plan.value().points.size() << " length=" << plan.value().length
         << " road=" << plan.value().road_length << " offroad=" << plan.value().offroad_length);

    // The autopilot follows the planned polyline deterministically.
    const KinematicRun first = run_kinematic(plan.value().points, 200000);
    const KinematicRun second = run_kinematic(plan.value().points, 200000);
    CHECK(first.completed);
    CHECK(first.follow.trace_hash == second.follow.trace_hash);
}
