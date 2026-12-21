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

} // namespace just_godot
