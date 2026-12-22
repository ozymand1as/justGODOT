#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// AI navigation graph reader (`.spg`, docs/playability-plan.md W6.4;
// jcause remaster gameplay/ai_graph.{hpp,cpp}).
//
// The shipped `Editor/AI_Graphs/*.spg` files are the original agents' walk
// graph. The layout is evidenced by every decoded entry (A1M1's
// `st_sea_puertoprimobeach.spg`: 498 nodes / 2,866 directed edges):
//
//   char magic[12]      "AI-GRAPH-9\0\0"
//   u32  reserved       (12 in every shipped file)
//   section*:
//       char name[12]   NUL padded
//       u32  size
//       u8   payload[size]
//       0..3 bytes      zero padding to a 4-byte boundary
//
//   AABBOX          f32[9]      (min xyz, max xyz, + 3 unnamed floats)
//   NODE POS        f32[3] * n  world positions
//   NODE ISENTER    u16[k]      enter-node indices
//   NODE ISHIDE     u8[n]       hide slot / 0xff = no hide
//   NODE ISCROUC    u8[n]       0/1
//   NODE ISROAD     u8[n]       0/1
//   CONVEX HULL     u16[k]
//   KDTREE TYPE     u8[n]       (opaque)
//   KDTREE SPLIT    f32[n]      (opaque)
//   NODE EDGEIND    u32[n] or u16[n]  first index into EDGE NODEIND
//   NODE EDGECNT    u8[n]       outgoing edge count
//   EDGE NODEIND    u16[m]      destination node indices
//
// Only the navigation fields are interpreted. KDTREE TYPE/SPLIT are kept as
// opaque bytes (with a length-prefixed hash) and the hull is retained but not
// used. Spatial queries use the native uniform grid below over the decoded
// node positions; the KDTREE bytes are never interpreted.
// Provenance: decoded (jcause); no conversion choice is made here.
// ---------------------------------------------------------------------------

struct JcVec3f {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Native deterministic uniform grid over the node XZ positions
// (docs/known-gaps-plan.md B5). This is OUR acceleration structure, labelled
// native: it is not an interpretation of the shipped KDTREE TYPE/SPLIT bytes,
// which stay opaque and are only retained and hashed. Cell size comes from the
// graph extent and nodes are inserted in node order, so equal inputs always
// produce equal buckets.
struct JcAiSpatialIndex {
    JcVec3f origin{};         // min XZ corner of the indexed extent
    float cell_size = 1.0f;   // metres per cell, from the graph extent
    std::uint32_t width = 0;  // cells along X
    std::uint32_t height = 0; // cells along Z
    // CSR buckets: cell (z * width + x) owns items[cell_begin[cell] ..
    // cell_begin[cell + 1]); items are node indices, ascending inside a cell.
    std::vector<std::uint32_t> cell_begin;
    std::vector<std::uint32_t> items;

    bool empty() const noexcept { return items.empty(); }
};

struct JcAiGraphNode {
    JcVec3f position{};
    std::uint8_t hide = 0xff; // 0xff = no hide slot
    bool crouch = false;
    bool road = false;
    bool enter = false;
    std::uint32_t edge_begin = 0;
    std::uint32_t edge_count = 0;
};

struct JcAiGraph {
    std::string source_name;
    JcVec3f bbox_min{};
    JcVec3f bbox_max{};
    // The three unnamed floats of the AABBOX section, retained verbatim.
    std::array<float, 3> bbox_extra{};
    std::vector<JcAiGraphNode> nodes;
    std::vector<std::uint16_t> edges; // flattened destination indices
    std::vector<std::uint16_t> hull;
    std::size_t enter_count = 0;
    std::size_t hide_count = 0;
    std::size_t crouch_count = 0;
    std::size_t road_count = 0;
    // Opaque kdtree payloads, retained byte for byte.
    std::vector<std::uint8_t> kdtree_type;
    std::vector<std::uint8_t> kdtree_split;
    // Native grid index over `nodes` (B5). Derived data: not part of the
    // canonical hash. The parser builds it; translate() keeps it in sync;
    // direct node edits require rebuild_spatial_index().
    JcAiSpatialIndex spatial_index;

    std::size_t node_count() const noexcept { return nodes.size(); }
    std::size_t edge_count() const noexcept { return edges.size(); }
    bool empty() const noexcept { return nodes.empty(); }

    // Shifts every node position and the bbox (world -> scene origin).
    void translate(const JcVec3f &delta) noexcept;

    // Rebuilds the native grid from the current node positions. Called by the
    // parser; call it again after editing node positions directly.
    void rebuild_spatial_index();

    // Nearest node by squared XZ distance; ties break to the lower index.
    // Returns `nodes.size()` when the graph is empty. Uses the native grid
    // when it is populated; the result is identical to the linear scan.
    std::size_t nearest(const JcVec3f &position) const noexcept;

    // Nearest authored cover node (crouch or hide slot) within
    // `max_distance` metres on XZ. Returns nodes.size() when none matches.
    std::size_t nearest_cover(const JcVec3f &position, float max_distance) const noexcept;

    // Nearest node by 3D distance within a horizontal and a vertical bound.
    // Interiors stack floors at the same XZ (the prison graph has ground and
    // upper-floor nodes within 1 m horizontally and 13 m vertically), so an
    // XZ-only query returns a node on the wrong floor. Ties break to the
    // lower index; returns nodes.size() when nothing is within both bounds.
    // Linear scan on purpose: the native grid is XZ-only and a vertical bound
    // cannot prune it correctly.
    std::size_t nearest_3d(const JcVec3f &position, float max_horizontal,
                           float max_vertical) const noexcept;

    // Deterministic outgoing edge selection. `salt` is the caller's stable
    // per-agent/seed value; the same node and salt always pick the same edge.
    // This is O(1) index arithmetic over the decoded edge lists, so it has no
    // spatial candidate search for the grid to accelerate.
    std::size_t next_edge(std::size_t node, std::uint32_t salt) const noexcept;

    // Length-prefixed FNV-1a 64 over the opaque kdtree bytes (both sections).
    std::uint64_t kdtree_hash() const noexcept;

    // FNV-1a 64 over the navigation fields in a fixed order (positions as
    // float bit patterns, flags, edge ranges, edges, hull, bbox, kdtree hash).
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one `.spg` graph blob.
// Inputs: `bytes` is one AI-GRAPH blob (shipped `.spg` payloads may bundle
// several of them back to back; this reader decodes one blob per call);
// `source` labels errors.
// Outputs: on success the typed graph.
// Errors (malformed): bad magic, a truncated section, inconsistent
// node/edge/flag sizes or out-of-range edge indices.
JCResult<JcAiGraph> jc_parse_ai_graph(std::span<const std::uint8_t> bytes,
                                      std::string_view source = "spg");

// Decodes every AI-GRAPH blob bundled in one `.spg` payload, in file order.
// The shipped files concatenate whole graphs (si_prisonfortress.spg holds
// three: the 523-node main prison, a 13-node and a 15-node annex); passing
// such a payload to jc_parse_ai_graph reads the first blob's sections and
// then trips over the next blob's magic. This splits at the magic and parses
// each span with the same decoder. Errors: no magic, or any blob fails to
// decode (the first error is returned).
JCResult<std::vector<JcAiGraph>> jc_parse_ai_graph_bundle(std::span<const std::uint8_t> bytes,
                                                          std::string_view source = "spg");

// --- Multi-level navigation (gate navigation.interior_ceiling, W14.22) ------
//
// A LEVEL is one connected walkable island: nodes joined by edges whose
// vertical delta is at most the capsule's step-up height (a level edge).
// Edges with a larger vertical delta are the stairs/ramps/ladders that join
// islands; they are kept as cross-level links with their 3D length. This
// follows the shipped graph's own floors instead of an arbitrary Y band:
// si_prisonfortress.spg blob 0 (523 nodes, y=71.1..84.9) splits into floor
// islands at y~73, ~79, ~83 and ~85 that the XZ graph stacked together.
// Provenance: native partition policy over the decoded graph (the reference
// exposes no level table).

// Vertical delta at or below which an edge is a same-level edge. The capsule
// step-up height (0.6 m, decoded section 7.10) is the natural bound.
inline constexpr float kJcAiDefaultLevelStep = 0.6f;

// One injected portal: a teleport position (a shipped CTeleport transform)
// and the radius around it whose graph nodes are linked across levels.
// Labelled native: the teleport command payload is a position only - no
// source/destination pair is decoded - so the portal links every level that
// has a node near the point.
struct JcAiPortal {
    std::array<float, 3> position{};
    float radius = 3.0f;
};

struct JcAiGraphLevelConfig {
    float max_level_step = kJcAiDefaultLevelStep;
};

enum class JcAiGraphLinkKind : std::uint8_t { graph_edge = 0, portal = 1 };

// One cross-level connection. Order is deterministic: graph edges first, in
// authored (node, edge) order; then portal links by portal index, level pair
// and direction.
struct JcAiGraphLevelLink {
    std::uint32_t from_node = 0;
    std::uint32_t to_node = 0;
    std::uint16_t from_level = 0;
    std::uint16_t to_level = 0;
    JcAiGraphLinkKind kind = JcAiGraphLinkKind::graph_edge;
    std::uint32_t portal = 0xffffffffu; // portal index for kind == portal
    float length = 0.0f;                // 3D node distance
};

// One level (walkable island). `nodes` is ascending.
struct JcAiGraphLevel {
    std::vector<std::uint32_t> nodes;
    float min_y = 0.0f;
    float max_y = 0.0f;
    float mean_y = 0.0f;
};

struct JcAiGraphLevels {
    // Sorted by (min_y, max_y, first node index), so ids are stable.
    std::vector<JcAiGraphLevel> levels;
    // Per node; every node is assigned.
    std::vector<std::uint16_t> node_level;
    std::vector<JcAiGraphLevelLink> links;
    std::size_t graph_link_count = 0;
    std::size_t portal_link_count = 0;
    std::uint64_t canonical_hash = 0;
};

// Partitions `graph` into levels and cross-level links, and adds portal links
// for each `portal` (bidirectional between the nearest node of each level
// within the radius). Errors (invalid_argument): a non-finite portal, a
// non-positive radius, or a non-finite/non-positive max_level_step.
JCResult<JcAiGraphLevels> jc_partition_ai_graph_levels(const JcAiGraph &graph,
                                                       const std::vector<JcAiPortal> &portals = {},
                                                       const JcAiGraphLevelConfig &config = {});

// --- Multi-level route planner ----------------------------------------------
//
// Deterministic Dijkstra over the graph's directed edges plus the partition's
// cross-level links, with 3D edge lengths and 3D start/goal snapping. This is
// the interior navigation planner: the vehicle route planner
// (src/physics/route_planner.hpp) plans a car over the terrain heightfield and
// cannot enter a building, while the `.spg` graph is the shipped interior
// walk graph. Determinism: (cost, node) priority order, ties to the lower node
// index, no unordered containers, no clock.

enum class JcAiRouteStatus : std::uint8_t {
    ok = 0,
    empty_graph = 1,
    start_unreachable = 2, // no node within the snap bounds
    goal_unreachable = 3,
    no_route = 4, // both snapped, no walkable path
};

const char *jc_ai_route_status_name(JcAiRouteStatus status) noexcept;

struct JcAiRouteConfig {
    // Snap bounds: horizontal distance and vertical distance to the nearest
    // node. Floors stack, so the vertical bound keeps a ground query from
    // snapping to a roof.
    float max_snap_horizontal = 25.0f;
    float max_snap_vertical = 8.0f;
    // Extra cost for a link that changes level (0 = pure 3D distance).
    float level_change_penalty = 0.0f;
};

// One maximal run of path nodes on the same level. `begin`/`end` are indices
// into JcAiRoute::nodes; `length` sums the 3D distances inside the run (the
// transition edge belongs to the link, not to either leg).
struct JcAiRouteLeg {
    std::uint16_t level = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    float length = 0.0f;
};

struct JcAiRoute {
    JcAiRouteStatus status = JcAiRouteStatus::empty_graph;
    std::uint32_t start_node = 0xffffffffu;
    std::uint32_t goal_node = 0xffffffffu;
    float start_snap = 0.0f; // 3D distance from the query to the snapped node
    float goal_snap = 0.0f;
    std::vector<std::uint32_t> nodes;
    std::vector<JcAiRouteLeg> legs;
    // JcAiGraphLevels::links indices used for the level changes, path order.
    std::vector<std::uint32_t> links_used;
    float length = 0.0f;
    std::uint64_t hash = 0;
};

// Plans a route between two world positions. `levels` must have been built
// from `graph` (node_level covers it and every link references a node).
// Errors (invalid_argument): non-finite start/goal, or a partition that does
// not match the graph. Routing outcomes (empty graph, snap misses, no path)
// are reported through JcAiRoute::status, not errors.
JCResult<JcAiRoute> jc_plan_ai_graph_route(const JcAiGraph &graph, const JcAiGraphLevels &levels,
                                           const std::array<float, 3> &start,
                                           const std::array<float, 3> &goal,
                                           const JcAiRouteConfig &config = {});

} // namespace just_godot
