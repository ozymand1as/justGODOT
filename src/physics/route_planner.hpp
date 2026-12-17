#pragma once

#include "assets/rds_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 8 (docs/next-steps.md): the NATIVE ROUTE PLANNER — a deterministic
// vehicle route planner for land vehicles (M9). Pure C++: no Godot, no Jolt,
// no file I/O, no wall clock. Engine-independent core.
//
// Provenance (docs/handoff.md resolution D2): the algorithm structure is
// PORTED from the original project's native planner
// (jcause/remaster/src/viewer/route_planner.{hpp,cpp}, itself a native
// reimplementation of the guest vehicle route planner). This is a NATIVE A*
// planner: it CREATES a route from terrain slope and static collision — it
// never reproduces the original road network and must NEVER be reported as
// an "original patrol graph" (docs/next-steps.md step 8;
// docs/decoding-reference.md section 7.13). Every constant below carries its
// own decoded/native label; the numeric planner policy (grid resolution,
// margins, road acceptance envelope, retry tiers, recovery ladder) is
// decoded from docs/decoding-reference.md section 7.13.
//
// Grid plan (section 7.13, decoded):
// - 10 m A* over the scene heightfield plus inflated static OBBs; 400,000
//   cell cap, 6,000 m max range, 36 m start/goal margin.
// - Default max climb/descent tan 1.35; chassis footprint half width 1.15,
//   half length 2.0, obstacle margin 0.55; slope cost weight 2.
// - A clear straight segment wins; greedy smoothing rechecks every segment;
//   ties choose the lower grid index; the FNV-1a plan hash covers the
//   status and the exact point bits.
// - Road graph from decoded `.rds` (src/assets/rds_reader.hpp): snap radius
//   180 m, vertical 60 m, connector weight 1.5, junction penalty 2 m; a
//   blocked direct connector accepts a road at <= 260 m and total <=
//   2x direct + 400 m; a clear direct segment keeps the shorter direct path
//   unless both connectors are <= 40 m and the total <= 1.15x + 30 m; every
//   road segment must pass the terrain/OBB checks; the fallback A* gets a
//   <= 35% cost discount within 24 m of road control points (a preference,
//   never a hard constraint).
// - Retry tiers (section 7.13, decoded; implementation native — the tier
//   policy is documented, the original mission-play tier code is not part
//   of the ported source): goal disc (the base planner's nearest-free-cell
//   endpoint search plus exact-goal anchoring) -> zero-inflation half-cell
//   -> nearest reachable closed cell plus exact goal. See
//   jc_plan_vehicle_route_with_retries.
// - Recovery ladder (section 7.13, decoded constants; application native):
//   primary climb 0.9, 0.6 after four stucks, fallback 1.35 (the planner's
//   own default max_climb). The stuck-reverse/heading-error driving-loop
//   recovery belongs to the LATER step-8 pieces (RPM/clutch model and the
//   Jolt VehicleConstraint backend) and is deliberately NOT built here.
//
// Coordinate frame: every input (start, goal, obstacle centres, `.rds`
// control points) is expressed in ONE world frame — the decoded terrain
// world frame of the TerrainHeightfield (origin (-16384, -16384), 64 m
// cells). The original planner carried a scene-recentring `origin` that it
// subtracted from `.rds` coordinates and added back for terrain sampling;
// the two cancelled, so the port works directly in the single world frame
// (the justGODOT native convention, docs/handoff.md D1: scene_origin
// {0,0,0} = absolute terrain-data coordinates). Terrain ground sampling is
// jc_terrain_sample_bilinear (the capsule-controller precedent): an
// out-of-span sample means "no ground" and blocks the cell/segment, exactly
// like the original height_at failure.
//
// Determinism: identical (start, goal, heightfield, slot, OBBs, road graph,
// config) -> bit-identical route and canonical state hash. No wall clock, no
// hidden state, no unordered containers: the A*/Dijkstra open sets are
// (cost, index)-ordered priority queues (ties break on the lower grid
// index), every scan is insertion order, and the hash is FNV-1a over the
// exact point bits. Bit-stable across recreation.
//
// Deferred step-8 pieces (LATER increments, not here): the native
// RPM/clutch model from authored `.pfx` curves, the Jolt VehicleConstraint
// backend (steering sign negated at the call site, clutch
// strength=max(derived,100) labelled stand-in), and seats/mounts (driver
// seat basis, mounted guns).
// ---------------------------------------------------------------------------

// --- Decoded planner policy constants (docs/decoding-reference.md section
// 7.13). Provenance: decoded. ------------------------------------------------

// Road acceptance envelope, blocked-direct branch: the final connector is
// at most 260 m and the total at most 2x direct + 400 m.
inline constexpr float kJCRouteRoadAcceptBlockedConnectorMeters = 260.0f;
inline constexpr float kJCRouteRoadAcceptBlockedTotalFactor = 2.0f;
inline constexpr float kJCRouteRoadAcceptBlockedTotalMeters = 400.0f;

// Road acceptance envelope, clear-direct branch: both connectors at most
// 40 m and the total at most 1.15x direct + 30 m.
inline constexpr float kJCRouteRoadAcceptClearConnectorMeters = 40.0f;
inline constexpr float kJCRouteRoadAcceptClearTotalFactor = 1.15f;
inline constexpr float kJCRouteRoadAcceptClearTotalMeters = 30.0f;

// Fallback A* road preference: a soft cost discount of at most 35% within
// 24 m of `.rds` control points.
inline constexpr float kJCRouteRoadBiasRadiusMeters = 24.0f;
inline constexpr float kJCRouteRoadBiasDiscount = 0.35f;

// Road-follow diagnostic: a polyline midpoint within 12 m of a control
// point counts as "following" that spline.
inline constexpr float kJCRouteRoadFollowRadiusMeters = 12.0f;

// Recovery climb ladder (section 7.13): primary climb 0.9, 0.6 after four
// stucks, fallback 1.35 (the planner default max_climb/max_descent).
inline constexpr float kJCRouteRecoveryClimbPrimary = 0.9f;
inline constexpr float kJCRouteRecoveryClimbAfterStucks = 0.6f;
inline constexpr float kJCRouteRecoveryClimbFallback = 1.35f;
inline constexpr std::size_t kJCRouteRecoveryStuckThreshold = 4;

// Returns the driving-loop climb limit for a stuck count: the primary 0.9
// until four stucks, then 0.6 (section 7.13, decoded constants). The
// last-resort fallback is the planner config's own max_climb (default
// 1.35). The stuck-driven re-plan loop itself belongs to the later
// VehicleConstraint increment. Pure; no state.
// Provenance: decoded (constants); the helper is native.
[[nodiscard]] inline float jc_route_recovery_climb(std::size_t stucks) noexcept {
    return stucks >= kJCRouteRecoveryStuckThreshold ? kJCRouteRecoveryClimbAfterStucks
                                                    : kJCRouteRecoveryClimbPrimary;
}

// --- Static OBB obstacles ---------------------------------------------------

// One static collision proxy the planner rasterises as blocked cells: an
// oriented box with an orthonormal local axis basis (rows axis[0..2]; the
// x axis carries the chassis half width, the z axis the chassis half
// length), the half extents, and the flat-top pair. `flat_top` with
// `top_y <= ground + 0.45` marks a low flat step that is drivable rather
// than an obstacle (ported rule). All floats must be finite; half extents
// must be >= 0 (the planner rejects, never coerces). The caller owns
// placement: the planner does not re-normalize or re-orthogonalize the
// basis. Provenance: the shape is the ported CollisionProxy projection;
// the flat-top step rule is ported from the original source.
struct JCRouteObstacle {
    std::array<float, 3> center{};
    std::array<std::array<float, 3>, 3> axis{}; // rows: local x/y/z axes
    std::array<float, 3> half{};
    bool flat_top = false;
    float top_y = 0.0f;
    // World AABB for the broad phase (center +/- half for an axis-aligned
    // box; the caller may supply a tighter/looser bound for rotated boxes —
    // the broad phase only skips candidates, the exact test decides).
    std::array<float, 3> bounds_min{};
    std::array<float, 3> bounds_max{};
};

// Builds one axis-aligned obstacle (identity basis). Inputs: centre and
// half extents in the world frame. Outputs: JCResult with the obstacle
// (flat_top false, top_y = center.y + half.y, AABB = center +/- half).
// Errors (invalid_argument): any non-finite float or a half extent <= 0
// (zero-thickness boxes are rejected, the JCStaticBoxDesc contract).
// Provenance: native helper over the ported proxy shape.
[[nodiscard]] JCResult<JCRouteObstacle>
jc_route_obstacle_axis_aligned(const std::array<float, 3> &center,
                               const std::array<float, 3> &half_extents) noexcept;

// --- Planner configuration --------------------------------------------------

// The planner configuration: ported defaults from the original source,
// every value labelled. Provenance: decoded (docs/decoding-reference.md
// section 7.13) unless noted native.
struct JCRoutePlannerConfig {
    // Grid resolution in metres. The shipped heightfield is 64 m/sample, so
    // smaller cells only refine the collision/edge test, not the terrain.
    // Decoded: 10 m.
    float cell_size = 10.0f;
    // Extra box around the start/goal pair. Decoded: 36 m.
    float margin = 36.0f;
    // Native drivability limits (tan of the slope angle). Labelled native:
    // the shipped terrain is sampled at 64 m and the kinematic vehicle step
    // has no authored climb limit; the 1.35 interval is the measured
    // envelope of the A1M1 corridor, so steeper cells are rejected and the
    // planner detours instead of climbing a wall the chassis cannot hold.
    // Decoded: 1.35 / 1.35.
    float max_climb = 1.35f;
    float max_descent = 1.35f;
    // Chassis footprint used to inflate static OBBs. Decoded: half width
    // 1.15, half length 2.0, obstacle margin 0.55.
    float half_width = 1.15f;
    float half_length = 2.0f;
    float obstacle_margin = 0.55f;
    // Per-metre cost of slope; higher values prefer flatter valleys.
    // Decoded: 2.
    float slope_weight = 2.0f;
    // Optional sea/water rejection (scene ground below this is not
    // drivable). Default: no rejection.
    float min_height = -1.0e9f;
    // Safety bounds; a plan that cannot fit is reported, never silently
    // truncated. Decoded: 400,000 cells / 6,000 m.
    std::size_t max_cells = 400000;
    float max_range = 6000.0f;
    // Greedy polyline smoothing (rechecks every segment). Native toggle
    // (the original shipped it on).
    bool smooth = true;
};

// --- Road-graph configuration and result ------------------------------------

// Road-spline routing configuration. Provenance: decoded (section 7.13:
// snap radius 180 m, vertical 60 m, connector weight 1.5, junction penalty
// 2 m; the turn threshold is the ported 20 deg default).
struct JCRouteRoadConfig {
    // Maximum horizontal distance from an endpoint to a candidate road point.
    float snap_radius = 180.0f;
    // Maximum |dy| from an endpoint to a candidate road point.
    float snap_height = 60.0f;
    // Off-road connector cost multiplier in the Dijkstra search, so a closer
    // disconnected component is not preferred over a connected one.
    float connector_weight = 1.5f;
    // Extra cost for crossing a decoded junction.
    float junction_penalty = 2.0f;
    // Heading change that counts as a turn.
    float turn_threshold_deg = 20.0f;
};

// One road-only route result (the decoded `.rds` spline graph Dijkstra).
// `points` are world-space positions with the exact start first and the
// exact goal last. Provenance: ported structure.
struct JCRouteRoadPlan {
    bool ok = false;
    // "ok", "degenerate", "no-snap", "no-road-path", "empty-road-graph".
    std::string status;
    std::vector<std::array<float, 3>> points;
    std::size_t splines_used = 0;
    int turns = 0;
    float length = 0.0f;
    float road_length = 0.0f;
    float offroad_start = 0.0f;
    float offroad_goal = 0.0f;
};

// --- Route plan result -------------------------------------------------------

// One plan. `points` are world-space positions with the sampled terrain
// height; the first is the exact start and the last the exact goal unless
// `goal_adjusted` is set (the goal cell was blocked/unreachable and the
// nearest free/reachable cell on the segment was used). `retry_tier`
// records which retry tier produced the plan (0 = base plan, 2 =
// zero-inflation half-cell, 3 = nearest reachable; the goal-disc tier 1 is
// the base planner's built-in nearest-free-cell endpoint search).
// Provenance: ported structure + native retry_tier.
struct JCRoutePlan {
    bool ok = false;
    bool direct = false; // a clear straight segment was found; no A* needed
    bool road = false;   // the plan follows/uses a decoded `.rds` graph
    bool goal_adjusted = false;
    // "direct", "ok", "road", "goal-blocked", "start-blocked", "no-path",
    // "range-exceeded", "cell-limit", "degenerate".
    std::string status;
    // Which planner produced the polyline. "direct"/"terrain" are the
    // native A* paths; "road" follows the authored `.rds` splines and falls
    // back to the native planner when the graph does not serve the
    // endpoints; "road-bias" marks an A* path the road graph influenced.
    // ALWAYS native — never an original patrol graph.
    std::string source = "terrain";
    std::vector<std::array<float, 3>> points;
    float length = 0.0f;
    float max_slope_deg = 0.0f;
    // Road diagnostics. `road_length` is the distance along the authored
    // spline points; `offroad_length` is the start/goal connector (road
    // plan) or the unfollowed remainder (road-bias plan).
    float road_length = 0.0f;
    float offroad_length = 0.0f;
    float snap_start_distance = 0.0f;
    float snap_goal_distance = 0.0f;
    std::size_t road_splines = 0;
    int road_turns = 0;
    // Straight-line diagnostic (always evaluated): the direct segment's
    // steepest sampled slope and whether it failed on terrain/slope or on a
    // static OBB. This explains why a grid plan was needed.
    float direct_slope_deg = 0.0f;
    bool direct_terrain_clear = false;
    bool direct_obstacle_clear = false;
    int grid_width = 0;
    int grid_height = 0;
    std::size_t free_cells = 0;
    std::size_t blocked_cells = 0;
    std::size_t visited = 0;
    // Canonical FNV-1a state hash over the status, flags and exact point
    // bits (ported) plus the retry tier. Deterministic for identical plans.
    std::uint64_t hash = 0;
    // 0 = base plan (includes the goal-disc tier), 2 = zero-inflation
    // half-cell tier, 3 = nearest-reachable tier. Set by
    // jc_plan_vehicle_route_with_retries.
    std::uint8_t retry_tier = 0;
};

// --- Segment clearance -------------------------------------------------------

// True when a vehicle can drive the straight world-space segment: terrain is
// sampled along it (jc_terrain_sample_bilinear) and every sampled point is
// inside the heightfield, above `min_height`, within the slope interval, and
// clear of inflated OBBs. `max_slope_deg` receives the steepest sampled
// slope. Terrain sampling failures (out of span, malformed field) make the
// segment NOT clear, never an error.
// Inputs: terrain/slot = the heightfield and its source slot; from/to = the
// segment endpoints; obstacles = the static OBBs (may be empty); config =
// the planner configuration.
// Outputs: JCResult<bool> — true when the segment is drivable end to end.
// Errors (invalid_argument): non-finite from/to or an invalid config.
// Provenance: ported from the original route_segment_clear.
[[nodiscard]] JCResult<bool>
jc_route_segment_clear(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                       const std::array<float, 3> &from, const std::array<float, 3> &to,
                       std::span<const JCRouteObstacle> obstacles,
                       const JCRoutePlannerConfig &config, float *max_slope_deg = nullptr);

// --- Road-only routing --------------------------------------------------------

// Routes over the decoded `.rds` spline graph only: every authored control
// point becomes a graph node, consecutive points of one spline are linked,
// junction links are linked with the junction penalty, and a Dijkstra
// (cost, id)-ordered open set finds the cheapest connector-weighted path
// between the endpoint snap candidates. Pure; deterministic.
// Inputs: start/goal = world-space endpoints; roads = the parsed `.rds`
// file; config = the road configuration.
// Outputs: JCResult<JCRouteRoadPlan>; a value with ok = false and a status
// is a legitimate "graph does not serve this pair" outcome, not an error.
// Errors (invalid_argument): non-finite start/goal or an invalid config.
// Provenance: ported from the original plan_road_route.
[[nodiscard]] JCResult<JCRouteRoadPlan> jc_plan_road_route(const std::array<float, 3> &start,
                                                           const std::array<float, 3> &goal,
                                                           const RdsFile &roads,
                                                           const JCRouteRoadConfig &config);

// --- Full native planning ------------------------------------------------------

// Plans a NATIVE route from `start` to `goal` in the terrain world frame.
// Order (ported): a clear straight segment wins; otherwise the decoded
// `.rds` graph is tried when it serves the pair within the acceptance
// envelope (section 7.13 constants) and every road segment passes the
// terrain/OBB checks; otherwise the 10 m grid A* runs over the heightfield
// and the inflated OBBs, with the road graph rasterised as a soft cost
// discount when present. The endpoint search is the goal-disc tier: the
// nearest free cell around start (8 rings) and goal (16 rings), with exact
// start/goal anchors appended only when the connecting segment is clear.
// Pure; deterministic; no wall clock; no map-iteration order.
// Inputs: terrain/slot = the heightfield and its source slot (default
// TerrainSourceSlot::Planner); start/goal = world-space endpoints;
// obstacles = the static OBBs (may be empty); roads = the decoded road
// graph (nullptr = none); config = the planner configuration.
// Outputs: JCResult<JCRoutePlan>. A value with ok = false and a status
// ("goal-blocked", "start-blocked", "no-path", "range-exceeded",
// "cell-limit", "degenerate") is a structured "no route" — never a crash,
// never fabricated geometry.
// Errors (invalid_argument): non-finite start/goal/config/obstacle floats,
// non-positive or zero-extent geometry. (malformed): a terrain field whose
// sample count is not 512*512.
// Provenance: ported from the original plan_vehicle_route; NATIVE planner,
// never an original patrol graph.
[[nodiscard]] JCResult<JCRoutePlan>
jc_plan_vehicle_route(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                      const std::array<float, 3> &start, const std::array<float, 3> &goal,
                      std::span<const JCRouteObstacle> obstacles, const RdsFile *roads = nullptr,
                      const JCRoutePlannerConfig &config = {});

// Retry-tier policy for jc_plan_vehicle_route_with_retries. The goal-disc
// tier (tier 1) is the base planner's built-in nearest-free-cell endpoint
// search plus exact-goal anchoring and is always active. Provenance: the
// tier ladder is decoded (section 7.13: "goal disc -> zero-inflation
// half-cell -> nearest reachable closed cell plus exact goal"); the flags
// and the implementation are native.
struct JCRouteRetryPolicy {
    // Tier 2: re-run the planner with zero obstacle inflation at half the
    // configured cell size (cell floor 2 m), so gaps the chassis inflation
    // sealed become passable. The whole tier runs zero-inflated (grid,
    // smoothing and anchors alike).
    bool zero_inflation_half_cell = true;
    // Tier 3: route to the nearest reachable closed cell to the goal (the
    // A* closed-set cell with the smallest heuristic, ties on the lower
    // grid index) and append the exact goal only when the connecting
    // segment is clear; goal_adjusted is set otherwise.
    bool nearest_reachable = true;
};

// Plans with the retry tiers: base plan first; when it fails with
// "goal-blocked" or "no-path" and the policy allows, tier 2 (zero-inflation
// half-cell) then tier 3 (nearest reachable closed cell plus exact goal)
// run in order. Every failure mode stays structured (ok = false + status);
// nothing is fabricated. `retry_tier` on the returned plan records the
// producing tier. Pure; deterministic; same error contracts as
// jc_plan_vehicle_route.
// Provenance: ported base + decoded tier ladder (section 7.13), native
// implementation; NATIVE planner, never an original patrol graph.
[[nodiscard]] JCResult<JCRoutePlan> jc_plan_vehicle_route_with_retries(
    const TerrainHeightfield &terrain, TerrainSourceSlot slot, const std::array<float, 3> &start,
    const std::array<float, 3> &goal, std::span<const JCRouteObstacle> obstacles,
    const RdsFile *roads, const JCRoutePlannerConfig &config, const JCRouteRetryPolicy &policy);

// --- Canonical hash -----------------------------------------------------------

// FNV-1a over the status, the flags, the road diagnostics and the exact
// point bits (ported field set) plus the retry tier. Used by tests and
// reports as the canonical plan state hash. Pure; deterministic.
// Provenance: ported from the original route_plan_hash.
[[nodiscard]] std::uint64_t jc_route_plan_hash(const JCRoutePlan &plan) noexcept;

} // namespace just_godot
