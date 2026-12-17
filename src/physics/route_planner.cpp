// Step 8 native route planner implementation. Ported from the original
// project's planner (jcause/remaster/src/viewer/route_planner.cpp) per
// docs/handoff.md resolution D2: same grid/A*/road/smoothing structure, same
// tie-breaking, same FNV-1a plan hash, relabelled into justGODOT types
// (std::array<float, 3> points, TerrainHeightfield + jc_terrain_sample_bilinear
// ground sampling, RdsFile road graph, JCResult/JCError contracts). This is a
// NATIVE A* planner — never an original patrol graph. See the module header
// for the per-constant provenance labels.
#include "physics/route_planner.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <utility>

namespace just_godot {
namespace {

constexpr float kSqrt2 = 1.41421356237f;
// Same expression as the original's per-use literal (180 / pi in float).
constexpr float kDegPerRad = 180.0f / 3.14159265358979323846f;
constexpr std::uint64_t kFnvOffset = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

using Point = std::array<float, 3>;

float point_length(const Point &a, const Point &b) noexcept {
    const float dx = b[0] - a[0];
    const float dy = b[1] - a[1];
    const float dz = b[2] - a[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

bool finite_point(const Point &p) noexcept {
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
}

JCError route_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "route_planner";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- Validation (never coerce; structured errors) -----------------------------

bool planner_config_valid(const JCRoutePlannerConfig &config, std::string &reason) noexcept {
    if (!std::isfinite(config.cell_size) || config.cell_size <= 0.0f) {
        reason = "cell_size must be finite and positive";
    } else if (!std::isfinite(config.margin) || config.margin < 0.0f) {
        reason = "margin must be finite and non-negative";
    } else if (!std::isfinite(config.max_climb) || config.max_climb < 0.0f) {
        reason = "max_climb must be finite and non-negative";
    } else if (!std::isfinite(config.max_descent) || config.max_descent < 0.0f) {
        reason = "max_descent must be finite and non-negative";
    } else if (!std::isfinite(config.half_width) || config.half_width < 0.0f) {
        reason = "half_width must be finite and non-negative";
    } else if (!std::isfinite(config.half_length) || config.half_length < 0.0f) {
        reason = "half_length must be finite and non-negative";
    } else if (!std::isfinite(config.obstacle_margin) || config.obstacle_margin < 0.0f) {
        reason = "obstacle_margin must be finite and non-negative";
    } else if (!std::isfinite(config.slope_weight) || config.slope_weight < 0.0f) {
        reason = "slope_weight must be finite and non-negative";
    } else if (!std::isfinite(config.min_height)) {
        reason = "min_height must be finite";
    } else if (config.max_cells == 0) {
        reason = "max_cells must be positive";
    } else if (!std::isfinite(config.max_range) || config.max_range <= 0.0f) {
        reason = "max_range must be finite and positive";
    } else {
        return true;
    }
    return false;
}

bool road_config_valid(const JCRouteRoadConfig &config, std::string &reason) noexcept {
    if (!std::isfinite(config.snap_radius) || config.snap_radius < 0.0f) {
        reason = "snap_radius must be finite and non-negative";
    } else if (!std::isfinite(config.snap_height) || config.snap_height < 0.0f) {
        reason = "snap_height must be finite and non-negative";
    } else if (!std::isfinite(config.connector_weight) || config.connector_weight <= 0.0f) {
        reason = "connector_weight must be finite and positive";
    } else if (!std::isfinite(config.junction_penalty) || config.junction_penalty < 0.0f) {
        reason = "junction_penalty must be finite and non-negative";
    } else if (!std::isfinite(config.turn_threshold_deg) || config.turn_threshold_deg < 0.0f) {
        reason = "turn_threshold_deg must be finite and non-negative";
    } else {
        return true;
    }
    return false;
}

bool obstacle_valid(const JCRouteObstacle &obstacle, std::string &reason) noexcept {
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(obstacle.center[i]) || !std::isfinite(obstacle.half[i]) ||
            !std::isfinite(obstacle.top_y) || !std::isfinite(obstacle.bounds_min[i]) ||
            !std::isfinite(obstacle.bounds_max[i])) {
            reason = "obstacle floats must be finite";
            return false;
        }
        if (obstacle.half[i] < 0.0f) {
            reason = "obstacle half extents must be non-negative";
            return false;
        }
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const float length = std::sqrt(obstacle.axis[axis][0] * obstacle.axis[axis][0] +
                                           obstacle.axis[axis][1] * obstacle.axis[axis][1] +
                                           obstacle.axis[axis][2] * obstacle.axis[axis][2]);
            if (!std::isfinite(length) || length <= 0.0f) {
                reason = "obstacle axis rows must be finite and nonzero";
                return false;
            }
        }
    }
    return true;
}

bool terrain_samples_valid(const TerrainHeightfield &terrain) noexcept {
    return terrain.samples.size() == kTerrainGridSampleCount;
}

// --- Ground sampling (jc_terrain_sample_bilinear; failure = no ground) --------

bool ground_height(const TerrainHeightfield &terrain, TerrainSourceSlot slot, float scene_x,
                   float scene_z, float &out) noexcept {
    const auto sample = jc_terrain_sample_bilinear(terrain, scene_x, scene_z, slot);
    if (!sample) {
        return false;
    }
    out = sample.value();
    return true;
}

// --- Hashing (ported FNV-1a) ---------------------------------------------------

std::uint64_t hash_bytes(std::uint64_t hash, const void *data, std::size_t size) {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t hash_float(std::uint64_t hash, float value) {
    return hash_bytes(hash, &value, sizeof(value));
}

// --- The planning grid (ported) ------------------------------------------------

struct RouteGrid {
    float min_x = 0.0f;
    float min_z = 0.0f;
    float cell = 10.0f;
    int width = 0;
    int height = 0;
    std::vector<float> heights;
    std::vector<std::uint8_t> free;

    [[nodiscard]] int index(int x, int z) const noexcept { return z * width + x; }
    [[nodiscard]] float scene_x(int x) const noexcept {
        return min_x + (static_cast<float>(x) + 0.5f) * cell;
    }
    [[nodiscard]] float scene_z(int z) const noexcept {
        return min_z + (static_cast<float>(z) + 0.5f) * cell;
    }
    [[nodiscard]] int cell_x(float scene) const noexcept {
        return static_cast<int>(std::floor((scene - min_x) / cell));
    }
    [[nodiscard]] int cell_z(float scene) const noexcept {
        return static_cast<int>(std::floor((scene - min_z) / cell));
    }
};

// Conservative point-vs-inflated-OBB test (ported). The chassis footprint
// expands the two horizontal local axes (x by half_width, z by half_length);
// the vertical test covers the body height band. A low flat step is
// drivable rather than an obstacle.
bool point_blocked(const JCRouteObstacle &proxy, float scene_x, float scene_z, float ground,
                   const JCRoutePlannerConfig &config) noexcept {
    if (proxy.flat_top && proxy.top_y <= ground + 0.45f) {
        return false;
    }
    const float px = scene_x;
    const float py = ground + 0.9f;
    const float pz = scene_z;
    const float dx = px - proxy.center[0];
    const float dy = py - proxy.center[1];
    const float dz = pz - proxy.center[2];
    const float lx = dx * proxy.axis[0][0] + dy * proxy.axis[0][1] + dz * proxy.axis[0][2];
    const float ly = dx * proxy.axis[1][0] + dy * proxy.axis[1][1] + dz * proxy.axis[1][2];
    const float lz = dx * proxy.axis[2][0] + dy * proxy.axis[2][1] + dz * proxy.axis[2][2];
    const float hx = proxy.half[0] + config.half_width + config.obstacle_margin;
    const float hy = proxy.half[1] + 0.9f;
    const float hz = proxy.half[2] + config.half_length + config.obstacle_margin;
    return std::abs(lx) <= hx && std::abs(ly) <= hy && std::abs(lz) <= hz;
}

bool point_blocked_by_world(std::span<const JCRouteObstacle> obstacles, float scene_x,
                            float scene_z, float ground,
                            const JCRoutePlannerConfig &config) noexcept {
    for (const auto &proxy : obstacles) {
        if (proxy.bounds_max[0] < scene_x - config.half_length ||
            proxy.bounds_min[0] > scene_x + config.half_length ||
            proxy.bounds_max[2] < scene_z - config.half_length ||
            proxy.bounds_min[2] > scene_z + config.half_length) {
            continue;
        }
        if (point_blocked(proxy, scene_x, scene_z, ground, config)) {
            return true;
        }
    }
    return false;
}

// Builds the candidate obstacle list once per segment (2D AABB overlap), so
// the per-sample obstacle test is cheap on the long legs (ported).
std::vector<const JCRouteObstacle *> segment_candidates(std::span<const JCRouteObstacle> obstacles,
                                                        const Point &from, const Point &to,
                                                        const JCRoutePlannerConfig &config) {
    std::vector<const JCRouteObstacle *> out;
    const float pad =
        std::max(config.half_width, config.half_length) + config.obstacle_margin + 0.5f;
    const float min_x = std::min(from[0], to[0]) - pad;
    const float max_x = std::max(from[0], to[0]) + pad;
    const float min_z = std::min(from[2], to[2]) - pad;
    const float max_z = std::max(from[2], to[2]) + pad;
    for (const auto &proxy : obstacles) {
        if (proxy.bounds_max[0] < min_x || proxy.bounds_min[0] > max_x ||
            proxy.bounds_max[2] < min_z || proxy.bounds_min[2] > max_z) {
            continue;
        }
        out.push_back(&proxy);
    }
    return out;
}

float segment_length(std::span<const Point> points) {
    float total = 0.0f;
    for (std::size_t i = 1; i < points.size(); ++i) {
        total += point_length(points[i], points[i - 1]);
    }
    return total;
}

// Nearest free cell around (cx, cz) within `max_ring` rings; ties break on
// the lower grid index (ported). -1 when no free cell is found.
int nearest_free_cell(const RouteGrid &grid, int cx, int cz, int max_ring) {
    if (cx >= 0 && cx < grid.width && cz >= 0 && cz < grid.height &&
        grid.free[grid.index(cx, cz)]) {
        return grid.index(cx, cz);
    }
    int best = -1;
    float best_distance = std::numeric_limits<float>::infinity();
    for (int ring = 1; ring <= max_ring && best < 0; ++ring) {
        for (int dz = -ring; dz <= ring; ++dz) {
            for (int dx = -ring; dx <= ring; ++dx) {
                // Only the ring boundary; interior was checked already.
                if (std::abs(dx) != ring && std::abs(dz) != ring) {
                    continue;
                }
                const int x = cx + dx;
                const int z = cz + dz;
                if (x < 0 || x >= grid.width || z < 0 || z >= grid.height) {
                    continue;
                }
                const int index = grid.index(x, z);
                if (!grid.free[index]) {
                    continue;
                }
                const float distance = static_cast<float>(dx * dx + dz * dz);
                if (distance < best_distance ||
                    (distance == best_distance && (best < 0 || index < best))) {
                    best_distance = distance;
                    best = index;
                }
            }
        }
    }
    return best;
}

// --- Segment clearance (ported route_segment_clear) ----------------------------

JCResult<bool> segment_clear_impl(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                                  const Point &from, const Point &to,
                                  std::span<const JCRouteObstacle> obstacles,
                                  const JCRoutePlannerConfig &config, float *max_slope_deg) {
    if (max_slope_deg != nullptr) {
        *max_slope_deg = 0.0f;
    }
    const Point delta{to[0] - from[0], to[1] - from[1], to[2] - from[2]};
    const float distance = point_length(from, to);
    if (distance < 1.0e-3f) {
        return JCResult<bool>::ok(true);
    }
    const auto candidates = segment_candidates(obstacles, from, to, config);
    const float step = std::max(2.0f, config.cell_size * 0.5f);
    const int samples = std::max(1, static_cast<int>(std::ceil(distance / step)));
    float previous_height = 0.0f;
    bool have_previous = false;
    bool clear = true;
    for (int i = 0; i <= samples; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(samples);
        const float x = from[0] + delta[0] * t;
        const float z = from[2] + delta[2] * t;
        float height = 0.0f;
        if (!ground_height(terrain, slot, x, z, height)) {
            return JCResult<bool>::ok(false);
        }
        if (height < config.min_height) {
            return JCResult<bool>::ok(false);
        }
        for (const auto *proxy : candidates) {
            if (point_blocked(*proxy, x, z, height, config)) {
                return JCResult<bool>::ok(false);
            }
        }
        if (have_previous && i > 0) {
            const float run = distance / static_cast<float>(samples);
            const float slope = (height - previous_height) / run;
            const float degrees = std::atan(std::abs(slope)) * kDegPerRad;
            if (max_slope_deg != nullptr) {
                *max_slope_deg = std::max(*max_slope_deg, degrees);
            }
            // Keep scanning on a slope rejection so the diagnostic reports
            // the segment's steepest sample, not only the first failure.
            if (slope > config.max_climb || slope < -config.max_descent) {
                clear = false;
            }
        }
        previous_height = height;
        have_previous = true;
    }
    return JCResult<bool>::ok(clear);
}

// --- The full pipeline (road preference + direct + grid A*) ---------------------

enum class RoutePipelineOutcome { Ok, CellLimit, StartBlocked, GoalBlocked, NoPath };

struct RoutePipelineParams {
    // Effective start cell size (config cell floored at 2 m; the retry
    // tier 2 halves it before the floor).
    float cell = 10.0f;
    // Tier 3: track the nearest reachable closed cell and treat the goal
    // cell as optional (the goal disc may have found no free cell).
    bool nearest_reachable = false;
    // Run the road preference and the road-bias rasterisation (false for
    // tier 3: the base plan already established the graph does not serve).
    bool try_roads = true;
};

RoutePipelineOutcome run_route_pipeline(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                                        const Point &start, const Point &goal,
                                        std::span<const JCRouteObstacle> obstacles,
                                        const RdsFile *roads, const JCRoutePlannerConfig &config,
                                        const RoutePipelineParams &params, JCRoutePlan &out) {
    const float straight = point_length(start, goal);

    // A clear straight segment is the best plan; no grid is needed.
    float direct_slope = 0.0f;
    const bool direct_clear =
        segment_clear_impl(terrain, slot, start, goal, obstacles, config, &direct_slope).value();
    out.direct_slope_deg = direct_slope;
    out.direct_terrain_clear =
        segment_clear_impl(terrain, slot, start, goal, {}, config, nullptr).value();
    out.direct_obstacle_clear = direct_clear;

    // Prefer the authored `.rds` spline graph when it actually serves this
    // pair (ported N10.14 policy; thresholds decoded, section 7.13). The
    // native thresholds below are policy, not asset data:
    //   * a blocked direct segment accepts a road if the final connector is
    //     at most 260 m and the total is at most 2x direct + 400 m;
    //   * a clear direct segment keeps the shorter direct path unless the
    //     road connectors are at most 40 m and the detour is at most
    //     1.15x + 30 m.
    if (roads != nullptr && params.try_roads) {
        const auto road_plan = jc_plan_road_route(start, goal, *roads, JCRouteRoadConfig{});
        if (road_plan && road_plan.value().ok) {
            const JCRouteRoadPlan &road_route = road_plan.value();
            const bool served =
                !direct_clear
                    ? road_route.offroad_goal <= kJCRouteRoadAcceptBlockedConnectorMeters &&
                          road_route.length <= straight * kJCRouteRoadAcceptBlockedTotalFactor +
                                                   kJCRouteRoadAcceptBlockedTotalMeters
                    : road_route.offroad_start <= kJCRouteRoadAcceptClearConnectorMeters &&
                          road_route.offroad_goal <= kJCRouteRoadAcceptClearConnectorMeters &&
                          road_route.length <= straight * kJCRouteRoadAcceptClearTotalFactor +
                                                   kJCRouteRoadAcceptClearTotalMeters;
            bool drivable = served;
            if (drivable) {
                for (std::size_t i = 1; i < road_route.points.size(); ++i) {
                    if (!segment_clear_impl(terrain, slot, road_route.points[i - 1],
                                            road_route.points[i], obstacles, config, nullptr)
                             .value()) {
                        drivable = false;
                        break;
                    }
                }
            }
            if (drivable) {
                out.ok = true;
                out.road = true;
                out.direct = false;
                out.status = "road";
                out.source = "road";
                out.points = road_route.points;
                out.length = road_route.length;
                out.road_length = road_route.road_length;
                out.offroad_length = road_route.offroad_start + road_route.offroad_goal;
                out.snap_start_distance = road_route.offroad_start;
                out.snap_goal_distance = road_route.offroad_goal;
                out.road_splines = road_route.splines_used;
                out.road_turns = road_route.turns;
                for (std::size_t i = 1; i < out.points.size(); ++i) {
                    float slope_deg = 0.0f;
                    segment_clear_impl(terrain, slot, out.points[i - 1], out.points[i], obstacles,
                                       config, &slope_deg);
                    out.max_slope_deg = std::max(out.max_slope_deg, slope_deg);
                }
                out.hash = jc_route_plan_hash(out);
                return RoutePipelineOutcome::Ok;
            }
        }
    }

    if (direct_clear) {
        out.ok = true;
        out.direct = true;
        out.status = "direct";
        out.source = "direct";
        float start_y = start[1];
        float goal_y = goal[1];
        ground_height(terrain, slot, start[0], start[2], start_y);
        ground_height(terrain, slot, goal[0], goal[2], goal_y);
        out.points = {Point{start[0], start_y, start[2]}, Point{goal[0], goal_y, goal[2]}};
        out.length = straight;
        out.max_slope_deg = direct_slope;
        out.hash = jc_route_plan_hash(out);
        return RoutePipelineOutcome::Ok;
    }

    // Grid bounds: start/goal box plus the margin; the cell grows by 1.25x
    // until the plan fits the cell cap (ported; reported, never truncated).
    float cell = std::max(2.0f, params.cell);
    float min_x = std::min(start[0], goal[0]) - config.margin;
    float max_x = std::max(start[0], goal[0]) + config.margin;
    float min_z = std::min(start[2], goal[2]) - config.margin;
    float max_z = std::max(start[2], goal[2]) + config.margin;
    int width = 0;
    int height = 0;
    for (;;) {
        width = static_cast<int>(std::ceil((max_x - min_x) / cell)) + 1;
        height = static_cast<int>(std::ceil((max_z - min_z) / cell)) + 1;
        const std::size_t cells =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (cells <= config.max_cells) {
            break;
        }
        cell *= 1.25f;
        if (cell > 80.0f) {
            out.status = "cell-limit";
            return RoutePipelineOutcome::CellLimit;
        }
    }

    RouteGrid grid;
    grid.min_x = min_x;
    grid.min_z = min_z;
    grid.cell = cell;
    grid.width = width;
    grid.height = height;
    const std::size_t count = static_cast<std::size_t>(width) * height;
    grid.heights.assign(count, 0.0f);
    grid.free.assign(count, 0);

    // Rasterise a soft cost discount around the authored `.rds` control
    // points (ported; decoded section 7.13: <= 35% within 24 m). This is a
    // preference, not a hard constraint: the same slope/slope-cost/OBB
    // checks still decide what is drivable, so a road that crosses a wall
    // or the sea is ignored by the A* search.
    std::vector<float> road_factor;
    bool road_bias = false;
    if (roads != nullptr && params.try_roads) {
        road_factor.assign(count, 1.0f);
        constexpr float kRoadRadius = kJCRouteRoadBiasRadiusMeters;
        constexpr float kRoadDiscount = kJCRouteRoadBiasDiscount;
        const int reach = std::max(1, static_cast<int>(std::ceil(kRoadRadius / grid.cell)));
        for (const auto &spline : roads->splines) {
            for (const auto &point : spline.points) {
                const float sx = point.x;
                const float sz = point.z;
                const int cx = grid.cell_x(sx);
                const int cz = grid.cell_z(sz);
                for (int dz = -reach; dz <= reach; ++dz) {
                    for (int dx = -reach; dx <= reach; ++dx) {
                        const int x = cx + dx;
                        const int z = cz + dz;
                        if (x < 0 || x >= width || z < 0 || z >= height) {
                            continue;
                        }
                        const float px = grid.scene_x(x);
                        const float pz = grid.scene_z(z);
                        const float distance =
                            std::sqrt((px - sx) * (px - sx) + (pz - sz) * (pz - sz));
                        if (distance > kRoadRadius) {
                            continue;
                        }
                        const float factor = 1.0f - kRoadDiscount * (1.0f - distance / kRoadRadius);
                        const int index = grid.index(x, z);
                        if (factor < road_factor[static_cast<std::size_t>(index)]) {
                            road_factor[static_cast<std::size_t>(index)] = factor;
                        }
                        road_bias = true;
                    }
                }
            }
        }
    }

    // Rasterise free/blocked cells: no ground, below min_height or inside
    // an inflated OBB blocks the cell (ported).
    for (int z = 0; z < height; ++z) {
        for (int x = 0; x < width; ++x) {
            const int index = grid.index(x, z);
            const float sx = grid.scene_x(x);
            const float sz = grid.scene_z(z);
            float h = 0.0f;
            if (!ground_height(terrain, slot, sx, sz, h)) {
                continue;
            }
            if (h < config.min_height) {
                continue;
            }
            grid.heights[index] = h;
            if (point_blocked_by_world(obstacles, sx, sz, h, config)) {
                continue;
            }
            grid.free[index] = 1;
            ++out.free_cells;
        }
    }
    out.blocked_cells = count - out.free_cells;
    out.grid_width = width;
    out.grid_height = height;

    const int start_x = grid.cell_x(start[0]);
    const int start_z = grid.cell_z(start[2]);
    const int goal_x = grid.cell_x(goal[0]);
    const int goal_z = grid.cell_z(goal[2]);
    const int start_cell = nearest_free_cell(grid, start_x, start_z, 8);
    if (start_cell < 0) {
        out.status = "start-blocked";
        return RoutePipelineOutcome::StartBlocked;
    }
    int goal_cell = nearest_free_cell(grid, goal_x, goal_z, 16);
    if (goal_cell < 0 && !params.nearest_reachable) {
        out.status = "goal-blocked";
        return RoutePipelineOutcome::GoalBlocked;
    }
    const bool goal_on_grid = goal_x >= 0 && goal_x < width && goal_z >= 0 && goal_z < height;
    out.goal_adjusted = goal_cell < 0 || !goal_on_grid || goal_cell != grid.index(goal_x, goal_z);

    const int goal_cx = goal_x;
    const int goal_cz = goal_z;
    const auto heuristic = [&](int index) {
        const int gx = index % width;
        const int gz = index / width;
        const float dx = static_cast<float>(gx - goal_cx) * cell;
        const float dz = static_cast<float>(gz - goal_cz) * cell;
        return std::sqrt(dx * dx + dz * dz);
    };

    // A* over the 8-neighbour grid (ported: same direction order, same
    // cost form, (f, index)-ordered open set so ties break on the lower
    // grid index — deterministic without any map iteration).
    const float infinity = std::numeric_limits<float>::infinity();
    std::vector<float> cost(count, infinity);
    std::vector<int> parent(count, -1);
    std::vector<std::uint8_t> closed(count, 0);
    using Node = std::pair<float, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    cost[static_cast<std::size_t>(start_cell)] = 0.0f;
    open.push({heuristic(start_cell), start_cell});

    constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    constexpr int kDz[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    bool found = false;
    int best_closed = -1;
    float best_heuristic = infinity;
    while (!open.empty()) {
        const int current = open.top().second;
        open.pop();
        if (closed[static_cast<std::size_t>(current)]) {
            continue;
        }
        closed[static_cast<std::size_t>(current)] = 1;
        ++out.visited;
        if (goal_cell >= 0 && current == goal_cell) {
            found = true;
            break;
        }
        if (params.nearest_reachable) {
            // Tier 3 tracking: the closed cell closest to the goal cell
            // (ties on the lower grid index).
            const float cell_heuristic = heuristic(current);
            if (cell_heuristic < best_heuristic ||
                (cell_heuristic == best_heuristic && (best_closed < 0 || current < best_closed))) {
                best_heuristic = cell_heuristic;
                best_closed = current;
            }
        }
        const int cx = current % width;
        const int cz = current / width;
        for (int dir = 0; dir < 8; ++dir) {
            const int nx = cx + kDx[dir];
            const int nz = cz + kDz[dir];
            if (nx < 0 || nx >= width || nz < 0 || nz >= height) {
                continue;
            }
            const int next = grid.index(nx, nz);
            if (!grid.free[static_cast<std::size_t>(next)] ||
                closed[static_cast<std::size_t>(next)]) {
                continue;
            }
            const float run = (dir < 4 ? cell : cell * kSqrt2);
            const float slope = (grid.heights[static_cast<std::size_t>(next)] -
                                 grid.heights[static_cast<std::size_t>(current)]) /
                                run;
            if (slope > config.max_climb || slope < -config.max_descent) {
                continue;
            }
            const float step_cost =
                run * (1.0f + config.slope_weight * std::abs(slope)) *
                (road_factor.empty() ? 1.0f : road_factor[static_cast<std::size_t>(next)]);
            const float next_cost = cost[static_cast<std::size_t>(current)] + step_cost;
            if (next_cost >= cost[static_cast<std::size_t>(next)]) {
                continue;
            }
            cost[static_cast<std::size_t>(next)] = next_cost;
            parent[static_cast<std::size_t>(next)] = current;
            open.push({next_cost + heuristic(next), next});
        }
    }

    std::vector<Point> cells;
    if (found) {
        for (int index = goal_cell; index >= 0; index = parent[static_cast<std::size_t>(index)]) {
            const int cx = index % width;
            const int cz = index / width;
            cells.push_back(Point{grid.scene_x(cx), grid.heights[static_cast<std::size_t>(index)],
                                  grid.scene_z(cz)});
            if (index == start_cell) {
                break;
            }
        }
        std::reverse(cells.begin(), cells.end());
    } else if (params.nearest_reachable && best_closed >= 0) {
        // Tier 3 endpoint: the nearest reachable closed cell.
        out.goal_adjusted = true;
        for (int index = best_closed; index >= 0; index = parent[static_cast<std::size_t>(index)]) {
            const int cx = index % width;
            const int cz = index / width;
            cells.push_back(Point{grid.scene_x(cx), grid.heights[static_cast<std::size_t>(index)],
                                  grid.scene_z(cz)});
            if (index == start_cell) {
                break;
            }
        }
        std::reverse(cells.begin(), cells.end());
    } else {
        out.status = "no-path";
        return RoutePipelineOutcome::NoPath;
    }

    // Exact start/goal anchors, only when they can be reached (ported).
    std::vector<Point> raw;
    float start_y = start[1];
    ground_height(terrain, slot, start[0], start[2], start_y);
    const Point anchored_start{start[0], start_y, start[2]};
    if (segment_clear_impl(terrain, slot, anchored_start, cells.front(), obstacles, config, nullptr)
            .value()) {
        raw.push_back(anchored_start);
    }
    raw.insert(raw.end(), cells.begin(), cells.end());
    float goal_y = goal[1];
    ground_height(terrain, slot, goal[0], goal[2], goal_y);
    const Point anchored_goal{goal[0], goal_y, goal[2]};
    if (segment_clear_impl(terrain, slot, cells.back(), anchored_goal, obstacles, config, nullptr)
            .value()) {
        raw.push_back(anchored_goal);
    } else {
        out.goal_adjusted = true;
    }

    // Greedy smoothing; every collapsed segment is rechecked (ported).
    if (config.smooth && raw.size() > 2) {
        std::vector<Point> smoothed;
        smoothed.push_back(raw.front());
        std::size_t i = 0;
        while (i + 1 < raw.size()) {
            std::size_t j = i + 1;
            const std::size_t limit = std::min(raw.size() - 1, i + 256);
            while (j + 1 <= limit &&
                   segment_clear_impl(terrain, slot, raw[i], raw[j + 1], obstacles, config, nullptr)
                       .value()) {
                ++j;
            }
            smoothed.push_back(raw[j]);
            i = j;
        }
        raw.swap(smoothed);
    }

    out.points = std::move(raw);
    out.ok = out.points.size() >= 2;
    out.status = out.ok ? "ok" : "degenerate";
    out.source = "terrain";
    out.length = segment_length(out.points);
    if (road_bias) {
        // Report how much of the chosen A* polyline actually follows an
        // authored spline (midpoint within 12 m) instead of claiming the
        // whole route is original. `road` marks that the graph influenced
        // the plan.
        out.road = true;
        out.source = "road-bias";
        constexpr float kFollowRadius = kJCRouteRoadFollowRadiusMeters;
        std::vector<std::uint32_t> followed;
        float followed_length = 0.0f;
        for (std::size_t i = 1; i < out.points.size(); ++i) {
            const Point midpoint{(out.points[i - 1][0] + out.points[i][0]) * 0.5f,
                                 (out.points[i - 1][1] + out.points[i][1]) * 0.5f,
                                 (out.points[i - 1][2] + out.points[i][2]) * 0.5f};
            float best = kFollowRadius * kFollowRadius;
            std::uint32_t best_spline = std::numeric_limits<std::uint32_t>::max();
            for (std::size_t s = 0; s < roads->splines.size(); ++s) {
                for (const auto &point : roads->splines[s].points) {
                    const float dx = point.x - midpoint[0];
                    const float dz = point.z - midpoint[2];
                    const float d2 = dx * dx + dz * dz;
                    if (d2 < best) {
                        best = d2;
                        best_spline = static_cast<std::uint32_t>(s);
                    }
                }
            }
            if (best_spline != std::numeric_limits<std::uint32_t>::max()) {
                followed_length += point_length(out.points[i], out.points[i - 1]);
                if (std::find(followed.begin(), followed.end(), best_spline) == followed.end()) {
                    followed.push_back(best_spline);
                }
            }
        }
        out.road_length = followed_length;
        out.offroad_length = std::max(0.0f, out.length - followed_length);
        out.road_splines = followed.size();
        out.road_turns = 0;
        for (std::size_t i = 1; i + 1 < out.points.size(); ++i) {
            const Point a{out.points[i][0] - out.points[i - 1][0],
                          out.points[i][1] - out.points[i - 1][1],
                          out.points[i][2] - out.points[i - 1][2]};
            const Point b{out.points[i + 1][0] - out.points[i][0],
                          out.points[i + 1][1] - out.points[i][1],
                          out.points[i + 1][2] - out.points[i][2]};
            const float horizontal_a = std::sqrt(a[0] * a[0] + a[2] * a[2]);
            const float horizontal_b = std::sqrt(b[0] * b[0] + b[2] * b[2]);
            if (horizontal_a < 0.5f || horizontal_b < 0.5f) {
                continue;
            }
            const float dot = (a[0] * b[0] + a[2] * b[2]) / (horizontal_a * horizontal_b);
            const float angle = std::acos(std::clamp(dot, -1.0f, 1.0f)) * kDegPerRad;
            if (angle > 20.0f) {
                ++out.road_turns;
            }
        }
    }
    for (std::size_t i = 1; i < out.points.size(); ++i) {
        float slope_deg = 0.0f;
        segment_clear_impl(terrain, slot, out.points[i - 1], out.points[i], obstacles, config,
                           &slope_deg);
        out.max_slope_deg = std::max(out.max_slope_deg, slope_deg);
    }
    out.hash = jc_route_plan_hash(out);
    return RoutePipelineOutcome::Ok;
}

} // namespace

// --- Public API ----------------------------------------------------------------

JCResult<JCRouteObstacle>
jc_route_obstacle_axis_aligned(const std::array<float, 3> &center,
                               const std::array<float, 3> &half_extents) noexcept {
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(center[i]) || !std::isfinite(half_extents[i])) {
            return JCResult<JCRouteObstacle>::err(route_error(
                JCErrorCode::invalid_argument, "obstacle center/half_extents must be finite"));
        }
        if (half_extents[i] <= 0.0f) {
            return JCResult<JCRouteObstacle>::err(route_error(
                JCErrorCode::invalid_argument, "obstacle half extents must be positive"));
        }
    }
    JCRouteObstacle obstacle;
    obstacle.center = center;
    obstacle.axis = {std::array<float, 3>{1.0f, 0.0f, 0.0f}, std::array<float, 3>{0.0f, 1.0f, 0.0f},
                     std::array<float, 3>{0.0f, 0.0f, 1.0f}};
    obstacle.half = half_extents;
    obstacle.flat_top = false;
    obstacle.top_y = center[1] + half_extents[1];
    for (std::size_t i = 0; i < 3; ++i) {
        obstacle.bounds_min[i] = center[i] - half_extents[i];
        obstacle.bounds_max[i] = center[i] + half_extents[i];
    }
    return JCResult<JCRouteObstacle>::ok(obstacle);
}

JCResult<bool> jc_route_segment_clear(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                                      const std::array<float, 3> &from,
                                      const std::array<float, 3> &to,
                                      std::span<const JCRouteObstacle> obstacles,
                                      const JCRoutePlannerConfig &config, float *max_slope_deg) {
    if (!finite_point(from) || !finite_point(to)) {
        return JCResult<bool>::err(
            route_error(JCErrorCode::invalid_argument, "segment endpoints must be finite"));
    }
    std::string reason;
    if (!planner_config_valid(config, reason)) {
        return JCResult<bool>::err(route_error(JCErrorCode::invalid_argument, std::move(reason)));
    }
    for (std::size_t i = 0; i < obstacles.size(); ++i) {
        if (!obstacle_valid(obstacles[i], reason)) {
            return JCResult<bool>::err(route_error(
                JCErrorCode::invalid_argument, "obstacle " + std::to_string(i) + ": " + reason));
        }
    }
    return segment_clear_impl(terrain, slot, from, to, obstacles, config, max_slope_deg);
}

JCResult<JCRouteRoadPlan> jc_plan_road_route(const std::array<float, 3> &start,
                                             const std::array<float, 3> &goal, const RdsFile &roads,
                                             const JCRouteRoadConfig &config) {
    if (!finite_point(start) || !finite_point(goal)) {
        return JCResult<JCRouteRoadPlan>::err(
            route_error(JCErrorCode::invalid_argument, "road route endpoints must be finite"));
    }
    std::string reason;
    if (!road_config_valid(config, reason)) {
        return JCResult<JCRouteRoadPlan>::err(
            route_error(JCErrorCode::invalid_argument, std::move(reason)));
    }

    JCRouteRoadPlan out;
    out.status = "empty-road-graph";

    // Flatten every authored control point into one graph. Coordinates are
    // used as authored: the planner runs in the single terrain world frame
    // (the original scene-recentring origin cancelled between road and
    // terrain coordinates — see the module header).
    struct Node {
        Point position{};
        std::uint32_t spline = 0;
        std::uint32_t point = 0;
    };
    std::vector<Node> nodes;
    std::size_t total = 0;
    for (const auto &spline : roads.splines) {
        total += spline.points.size();
    }
    if (total == 0) {
        return JCResult<JCRouteRoadPlan>::ok(out);
    }
    nodes.reserve(total);
    std::vector<std::vector<std::uint32_t>> node_id(roads.splines.size());
    for (std::size_t s = 0; s < roads.splines.size(); ++s) {
        node_id[s].resize(roads.splines[s].points.size());
        for (std::size_t p = 0; p < roads.splines[s].points.size(); ++p) {
            const auto &authored = roads.splines[s].points[p];
            Node node;
            node.position = Point{authored.x, authored.y, authored.z};
            node.spline = static_cast<std::uint32_t>(s);
            node.point = static_cast<std::uint32_t>(p);
            node_id[s][p] = static_cast<std::uint32_t>(nodes.size());
            nodes.push_back(node);
        }
    }

    std::vector<std::vector<std::pair<std::uint32_t, float>>> adjacency(nodes.size());
    const auto connect = [&](std::uint32_t a, std::uint32_t b, float extra) {
        if (a == b || a >= nodes.size() || b >= nodes.size()) {
            return;
        }
        const float distance = point_length(nodes[a].position, nodes[b].position);
        adjacency[a].emplace_back(b, distance + extra);
        adjacency[b].emplace_back(a, distance + extra);
    };
    for (std::size_t s = 0; s < roads.splines.size(); ++s) {
        const auto &points = roads.splines[s].points;
        for (std::size_t p = 1; p < points.size(); ++p) {
            connect(node_id[s][p - 1], node_id[s][p], 0.0f);
        }
    }
    for (const auto &junction : roads.junctions) {
        std::vector<std::uint32_t> members;
        members.reserve(junction.links.size());
        for (const auto &link : junction.links) {
            // Dangling authored links are preserved by the reader and
            // skipped here (the shipped set carries one).
            if (link.spline_index >= roads.splines.size() ||
                link.point_index >= roads.splines[link.spline_index].points.size()) {
                continue;
            }
            members.push_back(node_id[link.spline_index][link.point_index]);
        }
        std::sort(members.begin(), members.end());
        members.erase(std::unique(members.begin(), members.end()), members.end());
        for (std::size_t i = 0; i < members.size(); ++i) {
            for (std::size_t j = i + 1; j < members.size(); ++j) {
                connect(members[i], members[j], config.junction_penalty);
            }
        }
    }

    const auto candidates = [&](const Point &endpoint, std::vector<std::uint32_t> &out_ids) {
        out_ids.clear();
        for (std::uint32_t i = 0; i < nodes.size(); ++i) {
            const float dx = nodes[i].position[0] - endpoint[0];
            const float dy = nodes[i].position[1] - endpoint[1];
            const float dz = nodes[i].position[2] - endpoint[2];
            const float horizontal = std::sqrt(dx * dx + dz * dz);
            if (horizontal <= config.snap_radius && std::abs(dy) <= config.snap_height) {
                out_ids.push_back(i);
            }
        }
    };
    std::vector<std::uint32_t> start_ids;
    std::vector<std::uint32_t> goal_ids;
    candidates(start, start_ids);
    candidates(goal, goal_ids);
    if (start_ids.empty() || goal_ids.empty()) {
        out.status = "no-snap";
        return JCResult<JCRouteRoadPlan>::ok(out);
    }

    // Dijkstra over the flattened graph with a synthetic sink for the goal
    // connector (ported; (cost, id)-ordered open set — deterministic).
    const float infinity = std::numeric_limits<float>::infinity();
    const std::uint32_t sink = static_cast<std::uint32_t>(nodes.size());
    const std::size_t graph_size = nodes.size() + 1;
    std::vector<std::vector<std::pair<std::uint32_t, float>>> graph = adjacency;
    graph.emplace_back();
    std::vector<float> goal_raw(nodes.size(), -1.0f);
    for (const std::uint32_t id : goal_ids) {
        goal_raw[id] = point_length(goal, nodes[id].position);
        graph[id].emplace_back(sink, goal_raw[id] * config.connector_weight);
    }
    std::vector<float> cost(graph_size, infinity);
    std::vector<std::int32_t> previous(graph_size, -1);

    using Entry = std::pair<float, std::uint32_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
    for (const std::uint32_t id : start_ids) {
        const float connector = point_length(start, nodes[id].position) * config.connector_weight;
        if (connector < cost[id]) {
            cost[id] = connector;
            open.push({connector, id});
        }
    }

    bool found = false;
    while (!open.empty()) {
        const auto [current_cost, current] = open.top();
        open.pop();
        if (current_cost > cost[current]) {
            continue;
        }
        if (current == sink) {
            found = true;
            break;
        }
        for (const auto &[next, step] : graph[current]) {
            const float next_cost = current_cost + step;
            if (next_cost < cost[next]) {
                cost[next] = next_cost;
                previous[next] = static_cast<std::int32_t>(current);
                open.push({next_cost, next});
            }
        }
    }
    if (!found) {
        out.status = "no-road-path";
        return JCResult<JCRouteRoadPlan>::ok(out);
    }

    std::vector<std::uint32_t> path;
    for (std::int32_t id = previous[sink]; id >= 0; id = previous[static_cast<std::size_t>(id)]) {
        path.push_back(static_cast<std::uint32_t>(id));
    }
    std::reverse(path.begin(), path.end());
    if (path.empty()) {
        out.status = "no-road-path";
        return JCResult<JCRouteRoadPlan>::ok(out);
    }

    out.points.push_back(start);
    const auto push_point = [&](const Point &point) {
        if (out.points.empty() || point_length(out.points.back(), point) > 0.01f) {
            out.points.push_back(point);
        }
    };
    float road_length = 0.0f;
    std::size_t splines_used = 0;
    std::uint32_t last_spline = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t i = 0; i < path.size(); ++i) {
        push_point(nodes[path[i]].position);
        if (i > 0) {
            road_length += point_length(nodes[path[i]].position, nodes[path[i - 1]].position);
        }
        if (nodes[path[i]].spline != last_spline) {
            ++splines_used;
            last_spline = nodes[path[i]].spline;
        }
    }
    push_point(goal);

    out.offroad_start = point_length(start, nodes[path.front()].position);
    out.offroad_goal = point_length(goal, nodes[path.back()].position);
    out.road_length = road_length;
    out.length = road_length + out.offroad_start + out.offroad_goal;
    out.splines_used = splines_used;
    out.turns = 0;
    for (std::size_t i = 1; i + 1 < out.points.size(); ++i) {
        const Point a{out.points[i][0] - out.points[i - 1][0],
                      out.points[i][1] - out.points[i - 1][1],
                      out.points[i][2] - out.points[i - 1][2]};
        const Point b{out.points[i + 1][0] - out.points[i][0],
                      out.points[i + 1][1] - out.points[i][1],
                      out.points[i + 1][2] - out.points[i][2]};
        const float horizontal_a = std::sqrt(a[0] * a[0] + a[2] * a[2]);
        const float horizontal_b = std::sqrt(b[0] * b[0] + b[2] * b[2]);
        if (horizontal_a < 0.5f || horizontal_b < 0.5f) {
            continue;
        }
        const float dot = (a[0] * b[0] + a[2] * b[2]) / (horizontal_a * horizontal_b);
        const float angle = std::acos(std::clamp(dot, -1.0f, 1.0f)) * kDegPerRad;
        if (angle > config.turn_threshold_deg) {
            ++out.turns;
        }
    }
    out.ok = out.points.size() >= 2;
    out.status = out.ok ? "ok" : "degenerate";
    return JCResult<JCRouteRoadPlan>::ok(out);
}

namespace {

// Shared validation for the planning entry points. Null on success.
JCResult<JCRoutePlan> validate_plan_inputs(const TerrainHeightfield &terrain, const Point &start,
                                           const Point &goal,
                                           std::span<const JCRouteObstacle> obstacles,
                                           const JCRoutePlannerConfig &config) {
    if (!finite_point(start) || !finite_point(goal)) {
        return JCResult<JCRoutePlan>::err(
            route_error(JCErrorCode::invalid_argument, "route endpoints must be finite"));
    }
    std::string reason;
    if (!planner_config_valid(config, reason)) {
        return JCResult<JCRoutePlan>::err(
            route_error(JCErrorCode::invalid_argument, std::move(reason)));
    }
    for (std::size_t i = 0; i < obstacles.size(); ++i) {
        if (!obstacle_valid(obstacles[i], reason)) {
            return JCResult<JCRoutePlan>::err(route_error(
                JCErrorCode::invalid_argument, "obstacle " + std::to_string(i) + ": " + reason));
        }
    }
    if (!terrain_samples_valid(terrain)) {
        return JCResult<JCRoutePlan>::err(route_error(
            JCErrorCode::malformed, "terrain heightfield must carry " +
                                        std::to_string(kTerrainGridSampleCount) + " samples, got " +
                                        std::to_string(terrain.samples.size())));
    }
    return JCResult<JCRoutePlan>::ok(JCRoutePlan{});
}

} // namespace

JCResult<JCRoutePlan>
jc_plan_vehicle_route(const TerrainHeightfield &terrain, TerrainSourceSlot slot,
                      const std::array<float, 3> &start, const std::array<float, 3> &goal,
                      std::span<const JCRouteObstacle> obstacles, const RdsFile *roads,
                      const JCRoutePlannerConfig &config) {
    auto validated = validate_plan_inputs(terrain, start, goal, obstacles, config);
    if (!validated) {
        return validated;
    }
    JCRoutePlan out;
    const RoutePipelineParams params{std::max(2.0f, config.cell_size), false, true};
    run_route_pipeline(terrain, slot, start, goal, obstacles, roads, config, params, out);
    return JCResult<JCRoutePlan>::ok(out);
}

JCResult<JCRoutePlan> jc_plan_vehicle_route_with_retries(
    const TerrainHeightfield &terrain, TerrainSourceSlot slot, const std::array<float, 3> &start,
    const std::array<float, 3> &goal, std::span<const JCRouteObstacle> obstacles,
    const RdsFile *roads, const JCRoutePlannerConfig &config, const JCRouteRetryPolicy &policy) {
    auto validated = validate_plan_inputs(terrain, start, goal, obstacles, config);
    if (!validated) {
        return validated;
    }

    // Tier 0/1: the base plan (the goal-disc tier — nearest-free-cell
    // endpoint search plus exact-goal anchoring — is built into it).
    JCRoutePlan out;
    const float base_cell = std::max(2.0f, config.cell_size);
    run_route_pipeline(terrain, slot, start, goal, obstacles, roads, config,
                       RoutePipelineParams{base_cell, false, true}, out);
    if (out.ok) {
        out.retry_tier = 0;
        return JCResult<JCRoutePlan>::ok(out);
    }
    if (out.status != "goal-blocked" && out.status != "no-path") {
        out.retry_tier = 0;
        return JCResult<JCRoutePlan>::ok(out);
    }

    // Tier tagging: the retry tier is part of the canonical hash, so every
    // tier result is re-hashed after its tag is set (the pipeline itself
    // hashed with tier 0).
    const auto finalize = [](JCRoutePlan &plan, std::uint8_t tier) {
        plan.retry_tier = tier;
        plan.hash = jc_route_plan_hash(plan);
    };

    // Tier 2: zero-inflation half-cell. The whole tier runs zero-inflated
    // (grid rasterisation, smoothing and anchors alike) at half the
    // configured cell size (floor 2 m), so gaps the chassis inflation
    // sealed become passable.
    if (policy.zero_inflation_half_cell) {
        JCRoutePlan tier2;
        JCRoutePlannerConfig zeroed = config;
        zeroed.half_width = 0.0f;
        zeroed.half_length = 0.0f;
        zeroed.obstacle_margin = 0.0f;
        const float tier2_cell = std::max(2.0f, config.cell_size * 0.5f);
        run_route_pipeline(terrain, slot, start, goal, obstacles, roads, zeroed,
                           RoutePipelineParams{tier2_cell, false, true}, tier2);
        finalize(tier2, 2);
        if (tier2.ok) {
            return JCResult<JCRoutePlan>::ok(tier2);
        }
        out = std::move(tier2);
    }

    // Tier 3: nearest reachable closed cell plus exact goal. Full config
    // (the base rasterisation), but the search keeps the closed cell
    // closest to the goal and routes there when the goal disc cannot serve
    // it; the exact goal is appended only when its segment is clear. The
    // road preference already ran in the base plan and is not retried.
    if (policy.nearest_reachable) {
        JCRoutePlan tier3;
        run_route_pipeline(terrain, slot, start, goal, obstacles, roads, config,
                           RoutePipelineParams{base_cell, true, false}, tier3);
        finalize(tier3, 3);
        if (tier3.ok) {
            return JCResult<JCRoutePlan>::ok(tier3);
        }
        out = std::move(tier3);
    }

    // Failure: every tier stays structured (ok = false + status); the
    // returned plan carries the last attempt's diagnostics and tier tag.
    return JCResult<JCRoutePlan>::ok(out);
}

std::uint64_t jc_route_plan_hash(const JCRoutePlan &plan) noexcept {
    std::uint64_t hash = kFnvOffset;
    hash = hash_bytes(hash, plan.status.data(), plan.status.size());
    hash = hash_bytes(hash, &plan.ok, sizeof(plan.ok));
    hash = hash_bytes(hash, &plan.direct, sizeof(plan.direct));
    hash = hash_bytes(hash, &plan.road, sizeof(plan.road));
    hash = hash_bytes(hash, plan.source.data(), plan.source.size());
    hash = hash_bytes(hash, &plan.road_splines, sizeof(plan.road_splines));
    hash = hash_bytes(hash, &plan.road_turns, sizeof(plan.road_turns));
    hash = hash_float(hash, plan.road_length);
    hash = hash_float(hash, plan.offroad_length);
    hash = hash_bytes(hash, &plan.goal_adjusted, sizeof(plan.goal_adjusted));
    hash = hash_float(hash, plan.length);
    for (const auto &point : plan.points) {
        hash = hash_float(hash, point[0]);
        hash = hash_float(hash, point[1]);
        hash = hash_float(hash, point[2]);
    }
    // Retry tier appended after the ported field set (native addition).
    hash = hash_bytes(hash, &plan.retry_tier, sizeof(plan.retry_tier));
    return hash;
}

} // namespace just_godot
