// Step 8 native route planner tests (docs/next-steps.md step 8;
// docs/handoff.md decision D2; docs/decoding-reference.md section 7.13):
// synthetic heightfield/OBB/road fixtures only — no original assets for the
// core gates. The A1M1 road-route gate at the bottom is opt-in via
// JC_GAME_ROOT and skips itself in CI.
//
// Gates (ported from the original route_planner_tests.cpp where a
// counterpart exists, plus the step-8 retry-tier ladder):
// - a straight path plans when unobstructed (direct);
// - a path routes AROUND an inflated OBB obstacle (grid A* + smoothing);
// - the goal-disc tier resolves a blocked goal cell to the nearest free
//   cell (goal_adjusted, structured, never fabricated);
// - the retry tiers kick in when the goal is unreachable directly:
//   zero-inflation half-cell (tier 2) and nearest reachable closed cell +
//   exact goal (tier 3); a blocked goal returns a structured "no route";
// - steep terrain, min_height, off-terrain goals and invalid inputs stay
//   structured (never crash, never fabricate);
// - the road graph is preferred when it serves the pair, rejected when it
//   does not, and biases the fallback A* when present;
// - determinism: identical inputs twice -> bit-identical route + identical
//   canonical hash; a perturbed goal -> a different route.

#include "archive/archive_reader.hpp"
#include "assets/rds_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"
#include "physics/route_planner.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Point = std::array<float, 3>;

constexpr TerrainSourceSlot kSlot = TerrainSourceSlot::Planner;

// --- Synthetic terrain fixtures (512x512 u16, decoded grid shape) --------------

// u16 sample for a world height under the kDrawnU16 model (sample *
// 1785/65535). Tests never hardcode the scaled height: expectations go
// through jc_terrain_sample_bilinear itself.
std::uint16_t sample_for_height(float height) {
    return static_cast<std::uint16_t>(std::lround(height * 65535.0f / 1785.0f));
}

TerrainHeightfield make_flat_terrain(float height = 20.0f) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample_for_height(height));
    return field;
}

float sample_ground(const TerrainHeightfield &field, float x, float z) {
    const auto sample = jc_terrain_sample_bilinear(field, x, z, kSlot);
    REQUIRE(sample.has_value());
    return sample.value();
}

Point ground_point(const TerrainHeightfield &field, float x, float z) {
    return Point{x, sample_ground(field, x, z), z};
}

// --- Obstacle / road fixtures ---------------------------------------------------

JCRouteObstacle make_box(const Point &center, const Point &half) {
    const auto obstacle = jc_route_obstacle_axis_aligned(center, half);
    REQUIRE(obstacle.has_value());
    return obstacle.value();
}

RdsPoint road_point(float x, float y, float z) {
    return RdsPoint{x, y, z, 0.5f};
}

// The synthetic L-shaped road from the original tests: (50,50) -> (50,150)
// -> (250,150) -> (250,50), with one junction at the shared corner.
RdsFile make_l_roads(float y) {
    RdsFile roads;
    roads.declared_splines = 2;
    RdsSpline first;
    first.name = "synthetic_start";
    first.width = 8;
    first.kind = 3;
    first.points = {road_point(50.0f, y, 50.0f), road_point(50.0f, y, 150.0f)};
    RdsSpline second;
    second.name = "synthetic_corner";
    second.width = 8;
    second.kind = 3;
    second.points = {road_point(50.0f, y, 150.0f), road_point(250.0f, y, 150.0f),
                     road_point(250.0f, y, 50.0f)};
    roads.splines = {first, second};
    RdsJunction junction;
    junction.x = 50.0f;
    junction.y = y;
    junction.z = 150.0f;
    junction.links = {RdsJunctionLink{0, 1}, RdsJunctionLink{1, 0}};
    roads.junctions.push_back(junction);
    return roads;
}

bool segments_clear(const TerrainHeightfield &field, std::span<const JCRouteObstacle> obstacles,
                    const JCRoutePlannerConfig &config, const JCRoutePlan &plan) {
    for (std::size_t i = 1; i < plan.points.size(); ++i) {
        const auto clear = jc_route_segment_clear(field, kSlot, plan.points[i - 1], plan.points[i],
                                                  obstacles, config);
        if (!clear || !clear.value()) {
            return false;
        }
    }
    return true;
}

float point_distance(const Point &a, const Point &b) {
    const float dx = b[0] - a[0];
    const float dy = b[1] - a[1];
    const float dz = b[2] - a[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

} // namespace

TEST_CASE("route planner: straight unobstructed path plans direct", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // The fixture pins the kDrawnU16 round trip (sample * 1785/65535).
    CHECK(std::abs(sample_ground(terrain, -1000.0f, 50.0f) - 20.0f) < 0.05f);

    const Point start = ground_point(terrain, -1000.0f, 50.0f);
    const Point goal = ground_point(terrain, -500.0f, 50.0f);
    const auto plan_result = jc_plan_vehicle_route(terrain, kSlot, start, goal, {});
    REQUIRE(plan_result.has_value());
    const JCRoutePlan &plan = plan_result.value();
    CHECK(plan.ok);
    CHECK(plan.direct);
    CHECK(plan.status == "direct");
    CHECK(plan.source == "direct");
    CHECK(plan.points.size() == 2);
    CHECK(plan.length == Approx(500.0f).epsilon(0.001f));
    CHECK(plan.points.front()[1] == Approx(start[1]).margin(0.0f));
    CHECK(plan.points.back()[1] == Approx(goal[1]).margin(0.0f));
    CHECK(plan.max_slope_deg < 0.01f);
    CHECK(plan.hash != 0);
    CHECK(plan.visited == 0); // no grid was needed
    CHECK(plan.hash == jc_route_plan_hash(plan));
}

TEST_CASE("route planner: path routes around an inflated OBB obstacle", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // The original detour fixture, shifted into the terrain frame: a wall
    // across the start->goal line; the plan must detour around its far end.
    const auto wall = make_box(Point{-750.0f, sample_ground(terrain, -750.0f, 30.0f) + 0.9f, 30.0f},
                               Point{8.0f, 20.0f, 30.0f});
    const std::vector<JCRouteObstacle> obstacles{wall};

    const Point start = ground_point(terrain, -1000.0f, 50.0f);
    const Point goal = ground_point(terrain, -500.0f, 50.0f);
    const JCRoutePlannerConfig config;
    const auto plan_result =
        jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles, nullptr, config);
    REQUIRE(plan_result.has_value());
    const JCRoutePlan &plan = plan_result.value();
    CHECK(plan.ok);
    CHECK(!plan.direct);
    CHECK(plan.status == "ok");
    CHECK(plan.source == "terrain");
    CHECK(plan.points.size() >= 3);
    CHECK(plan.length > 500.0f);
    CHECK(plan.visited > 0);
    CHECK(plan.blocked_cells > 0);
    // Every smoothed segment is drivable by the same rule the planner used.
    CHECK(segments_clear(terrain, obstacles, config, plan));
    // The detour must clear the authored obstacle end (inflated z max is
    // 62.55; the grid row above it is z = 69).
    float highest_z = plan.points.front()[2];
    for (const auto &point : plan.points) {
        highest_z = std::max(highest_z, point[2]);
    }
    CHECK(highest_z > 63.0f);
    CHECK(plan.hash == jc_route_plan_hash(plan));
}

TEST_CASE("route planner: goal disc tier resolves a blocked goal cell", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // The goal sits inside a raw OBB: its cell is blocked, the goal-disc
    // tier (nearest free cell) must resolve the endpoint without
    // fabricating an exact goal.
    const auto wall = make_box(Point{-500.0f, sample_ground(terrain, -500.0f, 20.0f) + 0.9f, 20.0f},
                               Point{10.0f, 20.0f, 10.0f});
    const std::vector<JCRouteObstacle> obstacles{wall};

    const Point start = ground_point(terrain, -1000.0f, 20.0f);
    const Point goal = ground_point(terrain, -500.0f, 20.0f);
    const auto plan_result = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles);
    REQUIRE(plan_result.has_value());
    const JCRoutePlan &plan = plan_result.value();
    CHECK(plan.ok);
    CHECK(plan.status == "ok");
    CHECK(plan.goal_adjusted);
    CHECK(plan.points.size() >= 2);
    // The exact start anchor is reachable and kept.
    CHECK(point_distance(plan.points.front(), start) < 0.01f);
    // The endpoint is the adjusted cell, not the exact goal.
    CHECK(point_distance(plan.points.back(), goal) > 5.0f);
    CHECK(segments_clear(terrain, obstacles, JCRoutePlannerConfig{}, plan));
}

TEST_CASE("route planner: blocked start and sea-level terrain are structured", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // Start sealed by a large OBB: no free cell within the 8-ring search.
    const auto block =
        make_box(Point{-1000.0f, sample_ground(terrain, -1000.0f, 20.0f) + 0.9f, 20.0f},
                 Point{100.0f, 20.0f, 100.0f});
    const std::vector<JCRouteObstacle> obstacles{block};
    const Point start = ground_point(terrain, -1000.0f, 20.0f);
    const Point goal = ground_point(terrain, -500.0f, 20.0f);
    const auto sealed = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles);
    REQUIRE(sealed.has_value());
    CHECK(!sealed.value().ok);
    CHECK(sealed.value().status == "start-blocked");

    // Sea-level terrain under min_height: every cell is blocked.
    const auto sea = make_flat_terrain(5.0f);
    JCRoutePlannerConfig config;
    config.min_height = 10.0f;
    const auto sunk = jc_plan_vehicle_route(sea, kSlot, ground_point(sea, -1000.0f, 20.0f),
                                            ground_point(sea, -500.0f, 20.0f), {}, nullptr, config);
    REQUIRE(sunk.has_value());
    CHECK(!sunk.value().ok);
    CHECK(sunk.value().status == "start-blocked");
}

TEST_CASE("route planner: steep ridge has no route", "[route_planner]") {
    auto terrain = make_flat_terrain(20.0f);
    // A 200 m ridge across one decoded 64 m column, between start and goal.
    // The ramp gradient (180 m over 64 m = tan 2.8125) exceeds the 1.35
    // climb/descent cap on cardinal steps (28.1 m per 10 m cell) AND on
    // diagonal steps (28.1 m per 14.14 m = tan 1.99), so no grid route
    // exists in either direction.
    const std::size_t ridge_column = 32;
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        terrain.samples[static_cast<std::size_t>(z) * kTerrainGridWidth + ridge_column] =
            sample_for_height(200.0f);
    }
    const Point start = ground_point(terrain, -15000.0f, 0.0f);
    const Point goal = ground_point(terrain, -14000.0f, 0.0f);

    float slope = 0.0f;
    const auto clear = jc_route_segment_clear(terrain, kSlot, start, goal, {}, {}, &slope);
    REQUIRE(clear.has_value());
    CHECK(!clear.value());
    CHECK(slope > 45.0f);

    const auto plan = jc_plan_vehicle_route(terrain, kSlot, start, goal, {});
    REQUIRE(plan.has_value());
    CHECK(!plan.value().ok);
    CHECK(plan.value().status == "no-path");
}

TEST_CASE("route planner: goal outside the terrain is rejected", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // The node span ends at 16320; the goal 5900 m east of the start sits
    // far outside it (and inside the 6000 m range cap).
    const Point start = ground_point(terrain, 16000.0f, 0.0f);
    const Point goal{21900.0f, 20.0f, 0.0f};
    const auto plan = jc_plan_vehicle_route(terrain, kSlot, start, goal, {});
    REQUIRE(plan.has_value());
    CHECK(!plan.value().ok);
    CHECK(plan.value().status == "goal-blocked");
}

TEST_CASE("route planner: determinism across recreation and perturbed goal", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const auto first_box =
        make_box(Point{280.0f, sample_ground(terrain, 280.0f, 40.0f) + 0.9f, 40.0f},
                 Point{12.0f, 20.0f, 20.0f});
    const auto second_box =
        make_box(Point{400.0f, sample_ground(terrain, 400.0f, 60.0f) + 0.9f, 60.0f},
                 Point{10.0f, 20.0f, 18.0f});
    const std::vector<JCRouteObstacle> obstacles{first_box, second_box};

    const Point start = ground_point(terrain, 50.0f, 50.0f);
    const Point goal = ground_point(terrain, 550.0f, 50.0f);
    JCRoutePlan first;
    JCRoutePlan second;
    REQUIRE(jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles).has_value());
    first = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles).value();
    second = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles).value();
    CHECK(first.ok);
    CHECK(second.ok);
    CHECK(first.hash == second.hash);
    REQUIRE(first.points.size() == second.points.size());
    for (std::size_t i = 0; i < first.points.size(); ++i) {
        CHECK(first.points[i][0] == second.points[i][0]);
        CHECK(first.points[i][1] == second.points[i][1]);
        CHECK(first.points[i][2] == second.points[i][2]);
    }
    CHECK(first.hash == jc_route_plan_hash(first));

    // A perturbed goal produces a different route (and hash).
    const Point perturbed_goal = ground_point(terrain, 550.0f, 60.0f);
    const auto moved = jc_plan_vehicle_route(terrain, kSlot, start, perturbed_goal, obstacles);
    REQUIRE(moved.has_value());
    CHECK(moved.value().ok);
    CHECK(moved.value().hash != first.hash);
}

TEST_CASE("route planner: road spline preference", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const float y = sample_ground(terrain, 50.0f, 50.0f);
    // A block on the straight line start->goal; the authored L-shaped road
    // goes around it (the original road-preference fixture).
    const auto block = make_box(Point{150.0f, sample_ground(terrain, 150.0f, 50.0f) + 0.9f, 50.0f},
                                Point{20.0f, 5.0f, 20.0f});
    const std::vector<JCRouteObstacle> obstacles{block};
    const RdsFile roads = make_l_roads(y);

    const Point start = ground_point(terrain, 50.0f, 50.0f);
    const Point goal = ground_point(terrain, 250.0f, 50.0f);
    const auto plan_result = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles, &roads);
    REQUIRE(plan_result.has_value());
    const JCRoutePlan &plan = plan_result.value();
    CHECK(plan.ok);
    CHECK(plan.road);
    CHECK(plan.source == "road");
    CHECK(plan.status == "road");
    CHECK(plan.points.size() >= 4);
    CHECK(plan.road_splines == 2);
    CHECK(plan.road_turns >= 1);
    CHECK(plan.length == Approx(400.0f).epsilon(0.01f));
    CHECK(plan.road_length == Approx(400.0f).epsilon(0.01f));
    CHECK(plan.offroad_length < 0.5f);
    CHECK(plan.road_length == plan.length);
    for (const auto &point : plan.points) {
        CHECK(std::isfinite(point[0]));
        CHECK(std::isfinite(point[1]));
        CHECK(std::isfinite(point[2]));
    }

    // Without the graph the same blocked pair falls back to the A* planner.
    const auto fallback = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles, nullptr);
    REQUIRE(fallback.has_value());
    CHECK(fallback.value().ok);
    CHECK(!fallback.value().road);
    CHECK(fallback.value().source == "terrain");
    CHECK(fallback.value().points.size() >= 2);
    CHECK(fallback.value().length > 200.0f);
}

TEST_CASE("route planner: road graph rejects far endpoints, keeps direct", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const float y = sample_ground(terrain, 400.0f, 400.0f);
    RdsFile roads;
    roads.declared_splines = 1;
    RdsSpline only;
    only.name = "far_road";
    only.width = 6;
    only.points = {road_point(0.0f, y, 0.0f), road_point(50.0f, y, 0.0f)};
    roads.splines.push_back(only);

    const Point start = ground_point(terrain, 400.0f, 400.0f);
    const Point goal = ground_point(terrain, 500.0f, 400.0f);
    const auto plan = jc_plan_vehicle_route(terrain, kSlot, start, goal, {}, &roads);
    REQUIRE(plan.has_value());
    CHECK(plan.value().ok);
    CHECK(!plan.value().road);
    CHECK(plan.value().source == "direct");
    CHECK(plan.value().status == "direct");
}

TEST_CASE("route planner: road-bias source when the graph cannot serve", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const float y = sample_ground(terrain, 50.0f, 50.0f);
    // Block 1 sits on the direct line; block 2 sits on the road's middle
    // segment, so the road plan is rejected (not drivable) and the fallback
    // A* runs with the road-cost discount (source "road-bias").
    const auto block_line =
        make_box(Point{150.0f, sample_ground(terrain, 150.0f, 50.0f) + 0.9f, 50.0f},
                 Point{20.0f, 5.0f, 20.0f});
    const auto block_road =
        make_box(Point{150.0f, sample_ground(terrain, 150.0f, 150.0f) + 0.9f, 150.0f},
                 Point{20.0f, 5.0f, 20.0f});
    const std::vector<JCRouteObstacle> obstacles{block_line, block_road};
    const RdsFile roads = make_l_roads(y);

    const Point start = ground_point(terrain, 50.0f, 50.0f);
    const Point goal = ground_point(terrain, 250.0f, 50.0f);
    const auto plan = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles, &roads);
    REQUIRE(plan.has_value());
    CHECK(plan.value().ok);
    CHECK(!plan.value().direct);
    CHECK(plan.value().road);
    CHECK(plan.value().source == "road-bias");
    CHECK(plan.value().road_length >= 0.0f);
    CHECK(plan.value().offroad_length ==
          Approx(std::max(0.0f, plan.value().length - plan.value().road_length)).epsilon(0.001f));
}

TEST_CASE("route planner: ramp anchor heights", "[route_planner]") {
    // A gentle 2 m-per-64 m-column ramp (tan 0.03125, inside the limits).
    TerrainHeightfield terrain;
    terrain.samples.assign(kTerrainGridSampleCount, 0);
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x) {
            terrain.samples[static_cast<std::size_t>(z) * kTerrainGridWidth + x] =
                sample_for_height(20.0f + static_cast<float>(x) * 2.0f);
        }
    }
    const Point start = ground_point(terrain, -9344.0f, 50.0f);
    const Point goal = ground_point(terrain, -4224.0f, 50.0f);
    const auto plan = jc_plan_vehicle_route(terrain, kSlot, start, goal, {});
    REQUIRE(plan.has_value());
    CHECK(plan.value().ok);
    CHECK(plan.value().max_slope_deg > 0.0f);
    CHECK(plan.value().max_slope_deg < 20.0f);
    for (const auto &point : plan.value().points) {
        CHECK(sample_ground(terrain, point[0], point[2]) == Approx(point[1]).margin(0.01f));
    }
    CHECK(plan.value().points.front()[1] == Approx(start[1]).margin(0.01f));
    CHECK(plan.value().points.back()[1] == Approx(goal[1]).margin(0.01f));
}

TEST_CASE("route planner: retry tier 2 zero-inflation half-cell", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // A thin full-width wall at z = 4 (raw band [3, 5]): at 10 m cells its
    // inflated footprint seals one whole row of cell centres (no path), but
    // at half cell size with zero inflation no cell centre falls inside the
    // raw band — the tier-2 retry must find the crossing.
    const auto wall = make_box(Point{-750.0f, sample_ground(terrain, -750.0f, 4.0f) + 0.9f, 4.0f},
                               Point{400.0f, 5.0f, 1.0f});
    const std::vector<JCRouteObstacle> obstacles{wall};

    const Point start = ground_point(terrain, -1000.0f, -15.0f);
    const Point goal = ground_point(terrain, -500.0f, 15.0f);

    // Base plan: sealed.
    const auto base = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles);
    REQUIRE(base.has_value());
    CHECK(!base.value().ok);
    CHECK(base.value().status == "no-path");

    // Retry: tier 2 opens the crossing.
    const auto retried =
        jc_plan_vehicle_route_with_retries(terrain, kSlot, start, goal, obstacles, nullptr,
                                           JCRoutePlannerConfig{}, JCRouteRetryPolicy{});
    REQUIRE(retried.has_value());
    const JCRoutePlan &plan = retried.value();
    CHECK(plan.ok);
    CHECK(plan.retry_tier == 2);
    CHECK(plan.status == "ok");
    CHECK(plan.points.size() >= 2);
    // Half cell size: the tier-2 grid is finer than the base grid.
    CHECK(plan.grid_width > base.value().grid_width);
    // No cell centre of the final polyline falls inside the raw wall band.
    for (const auto &point : plan.points) {
        CHECK((point[2] < 3.0f - 0.01f || point[2] > 5.0f + 0.01f));
    }
    // The exact endpoints are anchored (their segments miss the wall).
    CHECK(point_distance(plan.points.front(), start) < 0.01f);
    CHECK(point_distance(plan.points.back(), goal) < 0.01f);
    CHECK(plan.hash == jc_route_plan_hash(plan));

    // Determinism: identical inputs twice -> identical route + hash.
    const auto again =
        jc_plan_vehicle_route_with_retries(terrain, kSlot, start, goal, obstacles, nullptr,
                                           JCRoutePlannerConfig{}, JCRouteRetryPolicy{});
    REQUIRE(again.has_value());
    CHECK(again.value().hash == plan.hash);
    REQUIRE(again.value().points.size() == plan.points.size());
    for (std::size_t i = 0; i < plan.points.size(); ++i) {
        CHECK(again.value().points[i][0] == plan.points[i][0]);
        CHECK(again.value().points[i][1] == plan.points[i][1]);
        CHECK(again.value().points[i][2] == plan.points[i][2]);
    }
}

TEST_CASE("route planner: retry tier 3 nearest reachable closed cell", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    // A thick full-width wall (raw band [1, 7]): sealed at 10 m inflated
    // resolution AND at the zero-inflation half cell, so tiers 0-2 fail and
    // tier 3 must route to the nearest reachable closed cell.
    const auto wall = make_box(Point{-750.0f, sample_ground(terrain, -750.0f, 4.0f) + 0.9f, 4.0f},
                               Point{400.0f, 5.0f, 3.0f});
    const std::vector<JCRouteObstacle> obstacles{wall};

    const Point start = ground_point(terrain, -1000.0f, -15.0f);
    const Point goal = ground_point(terrain, -500.0f, 15.0f);

    const auto base = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles);
    REQUIRE(base.has_value());
    CHECK(!base.value().ok);
    CHECK(base.value().status == "no-path");

    const auto retried =
        jc_plan_vehicle_route_with_retries(terrain, kSlot, start, goal, obstacles, nullptr,
                                           JCRoutePlannerConfig{}, JCRouteRetryPolicy{});
    REQUIRE(retried.has_value());
    const JCRoutePlan &plan = retried.value();
    CHECK(plan.ok);
    CHECK(plan.retry_tier == 3);
    CHECK(plan.goal_adjusted);
    CHECK(plan.points.size() >= 2);
    // The exact start is anchored; the endpoint is the nearest reachable
    // cell on the start side of the wall (~20 m south of the goal).
    CHECK(point_distance(plan.points.front(), start) < 0.01f);
    const float endpoint_goal_distance = point_distance(plan.points.back(), goal);
    CHECK(endpoint_goal_distance > 10.0f);
    CHECK(endpoint_goal_distance < 30.0f);
    CHECK(plan.points.back()[2] < 3.0f); // south of the wall band
    CHECK(segments_clear(terrain, obstacles, JCRoutePlannerConfig{}, plan));
}

TEST_CASE("route planner: retry policy off returns structured no-route", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const auto wall = make_box(Point{-750.0f, sample_ground(terrain, -750.0f, 4.0f) + 0.9f, 4.0f},
                               Point{400.0f, 5.0f, 3.0f});
    const std::vector<JCRouteObstacle> obstacles{wall};
    const Point start = ground_point(terrain, -1000.0f, -15.0f);
    const Point goal = ground_point(terrain, -500.0f, 15.0f);

    const JCRouteRetryPolicy policy;
    JCRouteRetryPolicy disabled{false, false};
    const auto retried = jc_plan_vehicle_route_with_retries(
        terrain, kSlot, start, goal, obstacles, nullptr, JCRoutePlannerConfig{}, disabled);
    REQUIRE(retried.has_value());
    CHECK(!retried.value().ok);
    CHECK(retried.value().status == "no-path");
    CHECK(retried.value().retry_tier == 0);
    (void)policy;
}

TEST_CASE("route planner: road route unit results", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const float y = sample_ground(terrain, 50.0f, 50.0f);
    const RdsFile roads = make_l_roads(y);
    const Point start{50.0f, y, 50.0f};
    const Point goal{250.0f, y, 50.0f};

    const auto route = jc_plan_road_route(start, goal, roads, JCRouteRoadConfig{});
    REQUIRE(route.has_value());
    CHECK(route.value().ok);
    CHECK(route.value().status == "ok");
    CHECK(route.value().points.size() == 4);
    CHECK(route.value().splines_used == 2);
    CHECK(route.value().turns == 2);
    CHECK(route.value().length == Approx(400.0f).epsilon(0.01f));
    CHECK(route.value().road_length == Approx(400.0f).epsilon(0.01f));
    CHECK(route.value().offroad_start < 0.01f);
    CHECK(route.value().offroad_goal < 0.01f);

    // Far endpoints: no snap.
    const auto far = jc_plan_road_route(Point{400.0f, y, 400.0f}, Point{500.0f, y, 400.0f}, roads,
                                        JCRouteRoadConfig{});
    REQUIRE(far.has_value());
    CHECK(!far.value().ok);
    CHECK(far.value().status == "no-snap");

    // Empty graph: structured, not an error.
    const RdsFile empty;
    const auto void_route = jc_plan_road_route(start, goal, empty, JCRouteRoadConfig{});
    REQUIRE(void_route.has_value());
    CHECK(!void_route.value().ok);
    CHECK(void_route.value().status == "empty-road-graph");

    // Non-finite endpoint: structured error.
    const auto invalid = jc_plan_road_route(
        Point{std::numeric_limits<float>::quiet_NaN(), y, 50.0f}, goal, roads, JCRouteRoadConfig{});
    REQUIRE_FALSE(invalid.has_value());
    CHECK(invalid.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("route planner: obstacle helper validation", "[route_planner]") {
    const auto good =
        jc_route_obstacle_axis_aligned(Point{1.0f, 2.0f, 3.0f}, Point{4.0f, 5.0f, 6.0f});
    REQUIRE(good.has_value());
    CHECK(good.value().center[0] == 1.0f);
    CHECK(good.value().axis[0][0] == 1.0f);
    CHECK(good.value().axis[1][1] == 1.0f);
    CHECK(good.value().axis[2][2] == 1.0f);
    CHECK(good.value().top_y == 7.0f);
    CHECK(good.value().bounds_min[0] == -3.0f);
    CHECK(good.value().bounds_max[2] == 9.0f);
    CHECK_FALSE(good.value().flat_top);

    const auto zero =
        jc_route_obstacle_axis_aligned(Point{0.0f, 0.0f, 0.0f}, Point{1.0f, 0.0f, 1.0f});
    REQUIRE_FALSE(zero.has_value());
    CHECK(zero.error().code == JCErrorCode::invalid_argument);

    const auto nan = jc_route_obstacle_axis_aligned(
        Point{std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}, Point{1.0f, 1.0f, 1.0f});
    REQUIRE_FALSE(nan.has_value());
    CHECK(nan.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("route planner: invalid inputs are structured errors", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const Point start = ground_point(terrain, -1000.0f, 50.0f);
    const Point goal = ground_point(terrain, -500.0f, 50.0f);
    const float nan_value = std::numeric_limits<float>::quiet_NaN();

    // Non-finite goal.
    const auto bad_goal =
        jc_plan_vehicle_route(terrain, kSlot, start, Point{nan_value, 0.0f, 0.0f}, {});
    REQUIRE_FALSE(bad_goal.has_value());
    CHECK(bad_goal.error().code == JCErrorCode::invalid_argument);

    // Invalid config.
    JCRoutePlannerConfig bad_config;
    bad_config.cell_size = 0.0f;
    const auto bad_cell =
        jc_plan_vehicle_route(terrain, kSlot, start, goal, {}, nullptr, bad_config);
    REQUIRE_FALSE(bad_cell.has_value());
    CHECK(bad_cell.error().code == JCErrorCode::invalid_argument);
    bad_config.cell_size = 10.0f;
    bad_config.margin = -1.0f;
    const auto bad_margin =
        jc_plan_vehicle_route(terrain, kSlot, start, goal, {}, nullptr, bad_config);
    REQUIRE_FALSE(bad_margin.has_value());
    CHECK(bad_margin.error().code == JCErrorCode::invalid_argument);

    // Malformed terrain (wrong sample count).
    TerrainHeightfield small_terrain;
    small_terrain.samples.assign(5, 0);
    const auto bad_terrain = jc_plan_vehicle_route(small_terrain, kSlot, start, goal, {});
    REQUIRE_FALSE(bad_terrain.has_value());
    CHECK(bad_terrain.error().code == JCErrorCode::malformed);

    // Hand-built obstacle with non-finite floats.
    JCRouteObstacle broken;
    broken.center[0] = nan_value;
    broken.axis[0] = Point{1.0f, 0.0f, 0.0f};
    broken.axis[1] = Point{0.0f, 1.0f, 0.0f};
    broken.axis[2] = Point{0.0f, 0.0f, 1.0f};
    broken.half = Point{1.0f, 1.0f, 1.0f};
    broken.top_y = 1.0f;
    broken.bounds_min = Point{-1.0f, -1.0f, -1.0f};
    broken.bounds_max = Point{1.0f, 1.0f, 1.0f};
    const std::vector<JCRouteObstacle> obstacles{broken};
    const auto bad_obstacle = jc_plan_vehicle_route(terrain, kSlot, start, goal, obstacles);
    REQUIRE_FALSE(bad_obstacle.has_value());
    CHECK(bad_obstacle.error().code == JCErrorCode::invalid_argument);

    // Segment clearance rejects non-finite endpoints.
    const auto bad_segment =
        jc_route_segment_clear(terrain, kSlot, start, Point{nan_value, 0.0f, 0.0f}, {}, {});
    REQUIRE_FALSE(bad_segment.has_value());
    CHECK(bad_segment.error().code == JCErrorCode::invalid_argument);

    // Road config rejects a zero connector weight.
    const RdsFile roads = make_l_roads(20.0f);
    JCRouteRoadConfig bad_road_config;
    bad_road_config.connector_weight = 0.0f;
    const auto bad_road = jc_plan_road_route(start, goal, roads, bad_road_config);
    REQUIRE_FALSE(bad_road.has_value());
    CHECK(bad_road.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("route planner: recovery climb ladder", "[route_planner]") {
    // Decoded constants (docs/decoding-reference.md section 7.13).
    CHECK(kJCRouteRecoveryClimbPrimary == Approx(0.9f));
    CHECK(kJCRouteRecoveryClimbAfterStucks == Approx(0.6f));
    CHECK(kJCRouteRecoveryClimbFallback == Approx(1.35f));
    CHECK(kJCRouteRecoveryClimbFallback == Approx(JCRoutePlannerConfig{}.max_climb));
    for (std::size_t stucks = 0; stucks < kJCRouteRecoveryStuckThreshold; ++stucks) {
        CHECK(jc_route_recovery_climb(stucks) == Approx(kJCRouteRecoveryClimbPrimary));
    }
    CHECK(jc_route_recovery_climb(kJCRouteRecoveryStuckThreshold) ==
          Approx(kJCRouteRecoveryClimbAfterStucks));
    CHECK(jc_route_recovery_climb(10) == Approx(kJCRouteRecoveryClimbAfterStucks));
}

TEST_CASE("route planner: canonical hash covers status and point bits", "[route_planner]") {
    const auto terrain = make_flat_terrain(20.0f);
    const Point start = ground_point(terrain, -1000.0f, 50.0f);
    const Point goal = ground_point(terrain, -500.0f, 50.0f);
    const auto plan_result = jc_plan_vehicle_route(terrain, kSlot, start, goal, {});
    REQUIRE(plan_result.has_value());
    JCRoutePlan plan = plan_result.value();
    const std::uint64_t base_hash = plan.hash;
    CHECK(base_hash != 0);
    CHECK(base_hash == jc_route_plan_hash(plan));

    // A changed point bit changes the hash.
    plan.points.front()[0] += 0.5f;
    CHECK(jc_route_plan_hash(plan) != base_hash);
    // A changed status changes the hash.
    plan = plan_result.value();
    plan.status = "tampered";
    CHECK(jc_route_plan_hash(plan) != base_hash);
}

// --- Optional corpus gate (opt-in via JC_GAME_ROOT) -----------------------------

TEST_CASE("corpus: A1M1 road route plans when JC_GAME_ROOT is set", "[route_planner][corpus]") {
    // Opt-in corpus gate: the installation is read-only throughout; nothing
    // is written or committed. The gate replays the original project's real
    // A1M1 road-route check (route_planner_tests.cpp test_real_a1m1_road_route)
    // in the single terrain world frame: authored coordinates = original
    // scene coordinates + the A1M1 scene recentring origin, which the
    // original planner cancelled between road and terrain coordinates.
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

    // Original test endpoints, used as decoded (authored world space): the
    // original planner subtracted the scene recentring origin
    // (14652.7, 74.2169, -13815.9) from BOTH the endpoints and the `.rds`
    // control points, so the pair geometry is frame-invariant and the
    // single-frame planner consumes the decoded values directly.
    const Point start{14291.4f, 120.3f, -14405.4f};
    const Point goal{12239.5f, 117.9f, -13739.1f};
    const auto route = jc_plan_road_route(start, goal, roads.value(), JCRouteRoadConfig{});
    REQUIRE(route.has_value());
    CHECK(route.value().ok);
    CHECK(route.value().splines_used >= 1);
    CHECK(route.value().road_length > 2500.0f);
    CHECK(route.value().offroad_goal < 260.0f);
    CHECK(route.value().turns >= 10);
    CHECK(route.value().points.size() >= 100);
    CHECK(route.value().offroad_start == Approx(4.6f).margin(2.0f));
    INFO("real A1M1 road route: road="
         << route.value().road_length << " offroad=" << route.value().offroad_start << "/"
         << route.value().offroad_goal << " length=" << route.value().length
         << " splines=" << route.value().splines_used << " turns=" << route.value().turns
         << " points=" << route.value().points.size());
}
