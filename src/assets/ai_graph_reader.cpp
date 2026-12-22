#include "assets/ai_graph_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <utility>

namespace just_godot {
namespace {

// --- deterministic hashing ---------------------------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

void hash_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void hash_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        hash_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void hash_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        hash_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void hash_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    hash_u32(hash, bits);
}

// --- bounded little-endian reads --------------------------------------------

std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

float read_float(std::span<const std::uint8_t> bytes, std::size_t offset) {
    float value = 0.0f;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

std::uint16_t read_u16(std::span<const std::uint8_t> bytes, std::size_t offset) {
    std::uint16_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

struct Section {
    std::size_t offset = 0;
    std::size_t size = 0;
};

JCError make_error(std::string_view source, std::size_t offset, std::string reason) {
    return JCError{JCErrorCode::malformed, std::string(source), offset, std::move(reason)};
}

// --- native spatial index (docs/known-gaps-plan.md B5) ----------------------

// Cell count along the long axis: roughly one cell per node up to a bound, so
// both tiny graphs and the 498-node shipped graph get a useful resolution.
constexpr std::size_t kSpatialIndexMaxAxisCells = 64;

std::uint32_t cell_coordinate(float value, float origin, float cell_size,
                              std::uint32_t cells) noexcept {
    if (!(value > origin)) {
        return 0; // also maps NaN to the first cell
    }
    const float scaled = (value - origin) / cell_size;
    if (!(scaled < static_cast<float>(cells))) {
        return cells - 1;
    }
    // scaled >= 0, so truncation is floor.
    return static_cast<std::uint32_t>(scaled);
}

std::uint32_t node_cell(const JcAiSpatialIndex &index, const JcVec3f &position) noexcept {
    const std::uint32_t x =
        cell_coordinate(position.x, index.origin.x, index.cell_size, index.width);
    const std::uint32_t z =
        cell_coordinate(position.z, index.origin.z, index.cell_size, index.height);
    return z * index.width + x;
}

// Fills the CSR buckets in place (no allocation): counting sort with node index
// as the insertion order. The cell metadata must already describe the nodes.
void fill_spatial_buckets(JcAiSpatialIndex &index,
                          const std::vector<JcAiGraphNode> &nodes) noexcept {
    const std::size_t cells = static_cast<std::size_t>(index.width) * index.height;
    if (index.cell_size <= 0.0f || index.cell_begin.size() != cells + 1 ||
        index.items.size() != nodes.size()) {
        return;
    }
    std::fill(index.cell_begin.begin(), index.cell_begin.end(), 0u);
    for (const JcAiGraphNode &node : nodes) {
        ++index.cell_begin[static_cast<std::size_t>(node_cell(index, node.position)) + 1];
    }
    for (std::size_t cell = 0; cell < cells; ++cell) {
        index.cell_begin[cell + 1] += index.cell_begin[cell];
    }
    // Backwards insertion keeps ascending node order inside every cell. After
    // it, cell_begin[c + 1] holds the start of cell c, so shift the offsets
    // left by one and restore the CSR invariant cell_begin[cell]..cell_begin[cell+1].
    for (std::size_t i = nodes.size(); i-- > 0;) {
        const std::size_t cell = node_cell(index, nodes[i].position);
        index.items[--index.cell_begin[cell + 1]] = static_cast<std::uint32_t>(i);
    }
    for (std::size_t cell = 0; cell < cells; ++cell) {
        index.cell_begin[cell] = index.cell_begin[cell + 1];
    }
    index.cell_begin[cells] = static_cast<std::uint32_t>(nodes.size());
}

// Ring search over the grid. `accept` filters candidates and `max_squared` is
// the linear scan's inclusion bound; the (distance, index) order matches the
// linear scan exactly, including the lowest-index tie break.
template <typename Accept>
std::size_t spatial_nearest(const JcAiSpatialIndex &index, const std::vector<JcAiGraphNode> &nodes,
                            const JcVec3f &position, float max_squared, Accept accept) noexcept {
    std::size_t best = nodes.size();
    float best_distance = 0.0f;
    const auto consider = [&](std::uint32_t cell) {
        for (std::uint32_t slot = index.cell_begin[cell]; slot < index.cell_begin[cell + 1];
             ++slot) {
            const std::size_t i = index.items[slot];
            if (!accept(nodes[i])) {
                continue;
            }
            const float dx = nodes[i].position.x - position.x;
            const float dz = nodes[i].position.z - position.z;
            const float distance = dx * dx + dz * dz;
            if (distance > max_squared) {
                continue;
            }
            if (best == nodes.size() || distance < best_distance ||
                (distance == best_distance && i < best)) {
                best = i;
                best_distance = distance;
            }
        }
    };

    const std::uint32_t query_x =
        cell_coordinate(position.x, index.origin.x, index.cell_size, index.width);
    const std::uint32_t query_z =
        cell_coordinate(position.z, index.origin.z, index.cell_size, index.height);
    consider(query_z * index.width + query_x);

    const std::uint32_t max_ring =
        std::max({query_x, query_z, index.width - 1 - query_x, index.height - 1 - query_z});
    const std::int64_t width = index.width;
    const std::int64_t height = index.height;
    for (std::uint32_t ring = 1; ring <= max_ring; ++ring) {
        // Any cell on this ring or beyond is at least (ring - 1) cells away.
        const double bound = static_cast<double>(ring - 1) * static_cast<double>(index.cell_size);
        const double limit = best == nodes.size() ? static_cast<double>(max_squared)
                                                  : static_cast<double>(best_distance);
        if (bound > 0.0 && bound * bound > limit * (1.0 + 1e-6) + 1e-6) {
            break; // strict margin: equal distances still need the ring
        }
        const std::int64_t x0 = static_cast<std::int64_t>(query_x) - ring;
        const std::int64_t x1 = static_cast<std::int64_t>(query_x) + ring;
        const std::int64_t z0 = static_cast<std::int64_t>(query_z) - ring;
        const std::int64_t z1 = static_cast<std::int64_t>(query_z) + ring;
        const auto visit = [&](std::int64_t x, std::int64_t z) {
            if (x < 0 || z < 0 || x >= width || z >= height) {
                return;
            }
            consider(static_cast<std::uint32_t>(z) * index.width + static_cast<std::uint32_t>(x));
        };
        for (std::int64_t x = x0; x <= x1; ++x) {
            visit(x, z0);
            if (z1 != z0) {
                visit(x, z1);
            }
        }
        for (std::int64_t z = z0 + 1; z < z1; ++z) {
            visit(x0, z);
            if (x1 != x0) {
                visit(x1, z);
            }
        }
    }
    return best;
}

} // namespace

void JcAiGraph::translate(const JcVec3f &delta) noexcept {
    for (JcAiGraphNode &node : nodes) {
        node.position.x += delta.x;
        node.position.y += delta.y;
        node.position.z += delta.z;
    }
    bbox_min.x += delta.x;
    bbox_min.y += delta.y;
    bbox_min.z += delta.z;
    bbox_max.x += delta.x;
    bbox_max.y += delta.y;
    bbox_max.z += delta.z;
    // The grid extent moves with the nodes; the buckets are refilled in place
    // so cell membership stays exact after the shift.
    spatial_index.origin.x += delta.x;
    spatial_index.origin.z += delta.z;
    if (!spatial_index.cell_begin.empty()) {
        fill_spatial_buckets(spatial_index, nodes);
    }
}

void JcAiGraph::rebuild_spatial_index() {
    spatial_index = JcAiSpatialIndex{};
    if (nodes.empty()) {
        return;
    }
    float min_x = nodes.front().position.x;
    float max_x = min_x;
    float min_z = nodes.front().position.z;
    float max_z = min_z;
    for (const JcAiGraphNode &node : nodes) {
        min_x = std::min(min_x, node.position.x);
        max_x = std::max(max_x, node.position.x);
        min_z = std::min(min_z, node.position.z);
        max_z = std::max(max_z, node.position.z);
    }
    const float extent_x = max_x - min_x;
    const float extent_z = max_z - min_z;
    const float extent = std::max(extent_x, extent_z);
    const std::size_t target = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::ceil(std::sqrt(static_cast<double>(nodes.size())))), 1,
        kSpatialIndexMaxAxisCells);
    float cell_size = extent > 0.0f ? extent / static_cast<float>(target) : 1.0f;
    if (!(cell_size > 0.0f)) {
        cell_size = 1.0f;
    }
    const auto axis_cells = [cell_size](float axis_extent) {
        if (!(axis_extent > 0.0f)) {
            return 1u;
        }
        const auto count = static_cast<std::uint32_t>(std::ceil(axis_extent / cell_size));
        return std::max(1u, count);
    };
    spatial_index.origin = {min_x, 0.0f, min_z};
    spatial_index.cell_size = cell_size;
    spatial_index.width = axis_cells(extent_x);
    spatial_index.height = axis_cells(extent_z);
    const std::size_t cells = static_cast<std::size_t>(spatial_index.width) * spatial_index.height;
    spatial_index.cell_begin.assign(cells + 1, 0u);
    spatial_index.items.resize(nodes.size());
    fill_spatial_buckets(spatial_index, nodes);
}

std::size_t JcAiGraph::nearest(const JcVec3f &position) const noexcept {
    if (!spatial_index.empty()) {
        return spatial_nearest(spatial_index, nodes, position,
                               std::numeric_limits<float>::infinity(),
                               [](const JcAiGraphNode &) { return true; });
    }
    std::size_t best = nodes.size();
    float best_distance = 0.0f;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const float dx = nodes[i].position.x - position.x;
        const float dz = nodes[i].position.z - position.z;
        const float distance = dx * dx + dz * dz;
        if (best == nodes.size() || distance < best_distance) {
            best = i;
            best_distance = distance;
        }
    }
    return best;
}

std::size_t JcAiGraph::nearest_cover(const JcVec3f &position, float max_distance) const noexcept {
    const float max_squared = max_distance * max_distance;
    if (!spatial_index.empty()) {
        return spatial_nearest(
            spatial_index, nodes, position, max_squared,
            [](const JcAiGraphNode &node) { return node.crouch || node.hide != 0xff; });
    }
    std::size_t best = nodes.size();
    float best_distance = 0.0f;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!nodes[i].crouch && nodes[i].hide == 0xff) {
            continue;
        }
        const float dx = nodes[i].position.x - position.x;
        const float dz = nodes[i].position.z - position.z;
        const float distance = dx * dx + dz * dz;
        if (distance > max_squared) {
            continue;
        }
        if (best == nodes.size() || distance < best_distance) {
            best = i;
            best_distance = distance;
        }
    }
    return best;
}

std::size_t JcAiGraph::nearest_3d(const JcVec3f &position, float max_horizontal,
                                  float max_vertical) const noexcept {
    std::size_t best = nodes.size();
    float best_distance = 0.0f;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const float dx = nodes[i].position.x - position.x;
        const float dy = nodes[i].position.y - position.y;
        const float dz = nodes[i].position.z - position.z;
        const float horizontal_squared = dx * dx + dz * dz;
        if (horizontal_squared > max_horizontal * max_horizontal || std::abs(dy) > max_vertical) {
            continue;
        }
        const float distance = horizontal_squared + dy * dy;
        if (best == nodes.size() || distance < best_distance) {
            best = i;
            best_distance = distance;
        }
    }
    return best;
}

std::size_t JcAiGraph::next_edge(std::size_t node, std::uint32_t salt) const noexcept {
    if (node >= nodes.size() || nodes[node].edge_count == 0) {
        return node;
    }
    const std::size_t index =
        nodes[node].edge_begin + static_cast<std::size_t>(salt % nodes[node].edge_count);
    if (index >= edges.size()) {
        return node;
    }
    return edges[index];
}

std::uint64_t JcAiGraph::kdtree_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash_u64(hash, static_cast<std::uint64_t>(kdtree_type.size()));
    for (const std::uint8_t byte : kdtree_type) {
        hash_byte(hash, byte);
    }
    hash_u64(hash, static_cast<std::uint64_t>(kdtree_split.size()));
    for (const std::uint8_t byte : kdtree_split) {
        hash_byte(hash, byte);
    }
    return hash;
}

std::uint64_t JcAiGraph::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash_u64(hash, static_cast<std::uint64_t>(nodes.size()));
    for (const JcAiGraphNode &node : nodes) {
        hash_f32(hash, node.position.x);
        hash_f32(hash, node.position.y);
        hash_f32(hash, node.position.z);
        hash_u32(hash, node.hide);
        hash_u32(hash, (node.crouch ? 1u : 0u) | (node.road ? 2u : 0u) | (node.enter ? 4u : 0u));
        hash_u32(hash, node.edge_begin);
        hash_u32(hash, node.edge_count);
    }
    hash_u64(hash, static_cast<std::uint64_t>(edges.size()));
    for (const std::uint16_t edge : edges) {
        hash_u32(hash, edge);
    }
    hash_u64(hash, static_cast<std::uint64_t>(hull.size()));
    for (const std::uint16_t node : hull) {
        hash_u32(hash, node);
    }
    hash_f32(hash, bbox_min.x);
    hash_f32(hash, bbox_min.y);
    hash_f32(hash, bbox_min.z);
    hash_f32(hash, bbox_max.x);
    hash_f32(hash, bbox_max.y);
    hash_f32(hash, bbox_max.z);
    for (const float extra : bbox_extra) {
        hash_f32(hash, extra);
    }
    hash_u64(hash, kdtree_hash());
    return hash;
}

JCResult<JcAiGraph> jc_parse_ai_graph(std::span<const std::uint8_t> bytes,
                                      std::string_view source) {
    if (bytes.size() < 32) {
        return JCResult<JcAiGraph>::err(make_error(source, 0, "AI graph payload is too short"));
    }
    const std::string_view magic(reinterpret_cast<const char *>(bytes.data()), 12);
    if (magic.rfind("AI-GRAPH-", 0) != 0) {
        return JCResult<JcAiGraph>::err(make_error(source, 0, "AI graph has no AI-GRAPH magic"));
    }

    std::map<std::string, Section> sections;
    std::size_t offset = 16; // magic[12] + u32 reserved
    while (offset + 16 <= bytes.size()) {
        const char *raw_name = reinterpret_cast<const char *>(bytes.data() + offset);
        std::size_t name_length = 0;
        while (name_length < 12 && raw_name[name_length] != '\0') {
            ++name_length;
        }
        const std::string name(raw_name, name_length);
        const std::uint32_t size = read_u32(bytes, offset + 12);
        const std::size_t payload = offset + 16;
        if (payload > bytes.size() || size > bytes.size() - payload) {
            return JCResult<JcAiGraph>::err(
                make_error(source, offset, "section '" + name + "' is truncated"));
        }
        if (!name.empty()) {
            sections.emplace(name, Section{payload, size});
        }
        offset = payload + size;
        offset = (offset + 3) & ~static_cast<std::size_t>(3);
        if (size == 0 && name.empty()) {
            break;
        }
    }

    const auto find_section = [&sections, source](const char *name) -> JCResult<Section> {
        const auto it = sections.find(name);
        if (it == sections.end()) {
            return JCResult<Section>::err(
                make_error(source, 0, std::string("AI graph has no '") + name + "' section"));
        }
        return JCResult<Section>::ok(it->second);
    };

    JcAiGraph out;
    out.source_name = std::string(source);
    const auto positions = find_section("NODE POS");
    if (!positions) {
        return JCResult<JcAiGraph>::err(positions.error());
    }
    if (positions.value().size == 0 || positions.value().size % 12 != 0) {
        return JCResult<JcAiGraph>::err(
            make_error(source, positions.value().offset, "malformed NODE POS section"));
    }
    const std::size_t count = positions.value().size / 12;
    out.nodes.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t base = positions.value().offset + i * 12;
        out.nodes[i].position = {
            read_float(bytes, base),
            read_float(bytes, base + 4),
            read_float(bytes, base + 8),
        };
        if (!std::isfinite(out.nodes[i].position.x) || !std::isfinite(out.nodes[i].position.y) ||
            !std::isfinite(out.nodes[i].position.z)) {
            return JCResult<JcAiGraph>::err(make_error(source, base, "non-finite node position"));
        }
    }

    if (const auto it = sections.find("AABBOX"); it != sections.end() && it->second.size >= 36) {
        out.bbox_min = {read_float(bytes, it->second.offset),
                        read_float(bytes, it->second.offset + 4),
                        read_float(bytes, it->second.offset + 8)};
        out.bbox_max = {read_float(bytes, it->second.offset + 12),
                        read_float(bytes, it->second.offset + 16),
                        read_float(bytes, it->second.offset + 20)};
        for (std::size_t i = 0; i < 3; ++i) {
            out.bbox_extra[i] = read_float(bytes, it->second.offset + 24 + i * 4);
        }
    }

    if (const auto it = sections.find("NODE ISHIDE"); it != sections.end()) {
        if (it->second.size != count) {
            return JCResult<JcAiGraph>::err(make_error(
                source, it->second.offset, "NODE ISHIDE size does not match the node count"));
        }
        for (std::size_t i = 0; i < count; ++i) {
            out.nodes[i].hide = bytes[it->second.offset + i];
            if (out.nodes[i].hide != 0xff) {
                ++out.hide_count;
            }
        }
    }
    if (const auto it = sections.find("NODE ISCROUC"); it != sections.end()) {
        if (it->second.size != count) {
            return JCResult<JcAiGraph>::err(make_error(
                source, it->second.offset, "NODE ISCROUC size does not match the node count"));
        }
        for (std::size_t i = 0; i < count; ++i) {
            out.nodes[i].crouch = bytes[it->second.offset + i] != 0;
            if (out.nodes[i].crouch) {
                ++out.crouch_count;
            }
        }
    }
    if (const auto it = sections.find("NODE ISROAD"); it != sections.end()) {
        if (it->second.size != count) {
            return JCResult<JcAiGraph>::err(make_error(
                source, it->second.offset, "NODE ISROAD size does not match the node count"));
        }
        for (std::size_t i = 0; i < count; ++i) {
            out.nodes[i].road = bytes[it->second.offset + i] != 0;
            if (out.nodes[i].road) {
                ++out.road_count;
            }
        }
    }
    if (const auto it = sections.find("NODE ISENTER"); it != sections.end()) {
        if (it->second.size % 2 != 0) {
            return JCResult<JcAiGraph>::err(
                make_error(source, it->second.offset, "NODE ISENTER is not a u16 list"));
        }
        const std::size_t entries = it->second.size / 2;
        for (std::size_t i = 0; i < entries; ++i) {
            const std::uint16_t node = read_u16(bytes, it->second.offset + i * 2);
            if (node >= count) {
                return JCResult<JcAiGraph>::err(make_error(source, it->second.offset + i * 2,
                                                           "NODE ISENTER index is out of range"));
            }
            if (!out.nodes[node].enter) {
                out.nodes[node].enter = true;
                ++out.enter_count;
            }
        }
    }
    if (const auto it = sections.find("CONVEX HULL"); it != sections.end()) {
        if (it->second.size % 2 != 0) {
            return JCResult<JcAiGraph>::err(
                make_error(source, it->second.offset, "CONVEX HULL is not a u16 list"));
        }
        const std::size_t entries = it->second.size / 2;
        out.hull.reserve(entries);
        for (std::size_t i = 0; i < entries; ++i) {
            const std::uint16_t node = read_u16(bytes, it->second.offset + i * 2);
            if (node >= count) {
                return JCResult<JcAiGraph>::err(make_error(source, it->second.offset + i * 2,
                                                           "CONVEX HULL index is out of range"));
            }
            out.hull.push_back(node);
        }
    }
    // Opaque kdtree payloads: retained byte for byte, never interpreted.
    if (const auto it = sections.find("KDTREE TYPE"); it != sections.end()) {
        out.kdtree_type.assign(
            bytes.begin() + static_cast<std::ptrdiff_t>(it->second.offset),
            bytes.begin() + static_cast<std::ptrdiff_t>(it->second.offset + it->second.size));
    }
    if (const auto it = sections.find("KDTREE SPLIT"); it != sections.end()) {
        out.kdtree_split.assign(
            bytes.begin() + static_cast<std::ptrdiff_t>(it->second.offset),
            bytes.begin() + static_cast<std::ptrdiff_t>(it->second.offset + it->second.size));
    }

    const auto edge_index = find_section("NODE EDGEIND");
    if (!edge_index) {
        return JCResult<JcAiGraph>::err(edge_index.error());
    }
    const auto edge_count = find_section("NODE EDGECNT");
    if (!edge_count) {
        return JCResult<JcAiGraph>::err(edge_count.error());
    }
    const auto edge_nodes = find_section("EDGE NODEIND");
    if (!edge_nodes) {
        return JCResult<JcAiGraph>::err(edge_nodes.error());
    }
    // Shipped files use either a u32 or a u16 NODE EDGEIND (both occur with
    // the same AI-GRAPH-9 magic); accept exactly the two observed widths.
    const bool edge_index_u32 = edge_index.value().size == count * 4;
    const bool edge_index_u16 = edge_index.value().size == count * 2;
    if ((!edge_index_u32 && !edge_index_u16) || edge_count.value().size != count ||
        edge_nodes.value().size % 2 != 0) {
        return JCResult<JcAiGraph>::err(
            make_error(source, edge_index.value().offset, "inconsistent edge sections"));
    }
    const std::size_t edge_total = edge_nodes.value().size / 2;
    out.edges.resize(edge_total);
    for (std::size_t i = 0; i < edge_total; ++i) {
        out.edges[i] = read_u16(bytes, edge_nodes.value().offset + i * 2);
        if (out.edges[i] >= count) {
            return JCResult<JcAiGraph>::err(make_error(source, edge_nodes.value().offset + i * 2,
                                                       "edge destination is out of range"));
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t begin = edge_index_u32
                                        ? read_u32(bytes, edge_index.value().offset + i * 4)
                                        : read_u16(bytes, edge_index.value().offset + i * 2);
        const std::uint8_t length = bytes[edge_count.value().offset + i];
        if (begin > edge_total || length > edge_total - begin) {
            return JCResult<JcAiGraph>::err(
                make_error(source, edge_index.value().offset, "node edge range is out of range"));
        }
        out.nodes[i].edge_begin = begin;
        out.nodes[i].edge_count = length;
    }
    // Labelled native acceleration structure over the decoded positions (B5).
    // The opaque KDTREE bytes above are neither read nor reinterpreted here.
    out.rebuild_spatial_index();
    return JCResult<JcAiGraph>::ok(std::move(out));
}

// --- Bundled payloads, multi-level partition and route planning ---------------
// (gate navigation.interior_ceiling, W14.22; docs/known-gaps-plan.md D5)

JCResult<std::vector<JcAiGraph>> jc_parse_ai_graph_bundle(std::span<const std::uint8_t> bytes,
                                                          std::string_view source) {
    constexpr std::string_view kMagicPrefix = "AI-GRAPH-";
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i + kMagicPrefix.size() <= bytes.size(); ++i) {
        if (std::memcmp(bytes.data() + i, kMagicPrefix.data(), kMagicPrefix.size()) == 0) {
            starts.push_back(i);
        }
    }
    if (starts.empty() || starts.front() != 0) {
        return JCResult<std::vector<JcAiGraph>>::err(
            make_error(source, 0, "AI graph bundle has no AI-GRAPH magic at offset 0"));
    }
    std::vector<JcAiGraph> graphs;
    graphs.reserve(starts.size());
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const std::size_t begin = starts[i];
        const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : bytes.size();
        JCResult<JcAiGraph> parsed = jc_parse_ai_graph(bytes.subspan(begin, end - begin), source);
        if (!parsed.has_value()) {
            return JCResult<std::vector<JcAiGraph>>::err(parsed.error());
        }
        graphs.push_back(std::move(parsed.value()));
    }
    return JCResult<std::vector<JcAiGraph>>::ok(std::move(graphs));
}

namespace {

float node_distance_3d(const JcAiGraphNode &a, const JcAiGraphNode &b) noexcept {
    const float dx = b.position.x - a.position.x;
    const float dy = b.position.y - a.position.y;
    const float dz = b.position.z - a.position.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

struct DisjointSet {
    std::vector<std::uint32_t> parent;

    explicit DisjointSet(std::size_t count) : parent(count) {
        std::iota(parent.begin(), parent.end(), 0u);
    }

    std::uint32_t find(std::uint32_t value) noexcept {
        while (parent[value] != value) {
            parent[value] = parent[parent[value]];
            value = parent[value];
        }
        return value;
    }

    // The root is always the smallest member, so component ids are stable.
    void unite(std::uint32_t a, std::uint32_t b) noexcept {
        a = find(a);
        b = find(b);
        if (a == b) {
            return;
        }
        if (b < a) {
            std::swap(a, b);
        }
        parent[b] = a;
    }
};

} // namespace

JCResult<JcAiGraphLevels> jc_partition_ai_graph_levels(const JcAiGraph &graph,
                                                       const std::vector<JcAiPortal> &portals,
                                                       const JcAiGraphLevelConfig &config) {
    if (!std::isfinite(config.max_level_step) || !(config.max_level_step > 0.0f)) {
        return JCResult<JcAiGraphLevels>::err(
            JCError{JCErrorCode::invalid_argument, "ai_graph_levels", 0,
                    "max_level_step must be finite and positive"});
    }
    for (std::size_t i = 0; i < portals.size(); ++i) {
        for (const float value : portals[i].position) {
            if (!std::isfinite(value)) {
                return JCResult<JcAiGraphLevels>::err(JCError{JCErrorCode::invalid_argument,
                                                              "ai_graph_levels", i,
                                                              "portal position must be finite"});
            }
        }
        if (!std::isfinite(portals[i].radius) || !(portals[i].radius > 0.0f)) {
            return JCResult<JcAiGraphLevels>::err(
                JCError{JCErrorCode::invalid_argument, "ai_graph_levels", i,
                        "portal radius must be finite and positive"});
        }
    }

    JcAiGraphLevels out;
    const std::size_t count = graph.nodes.size();
    out.node_level.assign(count, 0);
    if (count == 0) {
        out.canonical_hash = kFnvOffsetBasis;
        return JCResult<JcAiGraphLevels>::ok(std::move(out));
    }

    // 1. Same-level islands: union over edges within the vertical step.
    DisjointSet sets(count);
    for (std::size_t node = 0; node < count; ++node) {
        for (std::uint32_t e = 0; e < graph.nodes[node].edge_count; ++e) {
            const std::uint16_t to = graph.edges[graph.nodes[node].edge_begin + e];
            if (std::abs(graph.nodes[to].position.y - graph.nodes[node].position.y) <=
                config.max_level_step) {
                sets.unite(static_cast<std::uint32_t>(node), to);
            }
        }
    }
    std::vector<std::vector<std::uint32_t>> groups;
    std::vector<std::int32_t> group_of_root(count, -1);
    for (std::size_t node = 0; node < count; ++node) {
        const std::uint32_t root = sets.find(static_cast<std::uint32_t>(node));
        if (group_of_root[root] < 0) {
            group_of_root[root] = static_cast<std::int32_t>(groups.size());
            groups.emplace_back();
        }
        groups[static_cast<std::size_t>(group_of_root[root])].push_back(
            static_cast<std::uint32_t>(node));
    }

    // 2. Level records, sorted by (min_y, max_y, first node) for stable ids.
    struct LevelDraft {
        std::vector<std::uint32_t> nodes;
        float min_y = 0.0f;
        float max_y = 0.0f;
        float mean_y = 0.0f;
        std::uint32_t first = 0;
    };
    std::vector<LevelDraft> drafts;
    drafts.reserve(groups.size());
    for (std::vector<std::uint32_t> &nodes : groups) {
        LevelDraft draft;
        draft.nodes = std::move(nodes);
        draft.first = draft.nodes.front();
        draft.min_y = graph.nodes[draft.first].position.y;
        draft.max_y = draft.min_y;
        double sum = 0.0;
        for (const std::uint32_t node : draft.nodes) {
            draft.min_y = std::min(draft.min_y, graph.nodes[node].position.y);
            draft.max_y = std::max(draft.max_y, graph.nodes[node].position.y);
            sum += static_cast<double>(graph.nodes[node].position.y);
        }
        draft.mean_y = static_cast<float>(sum / static_cast<double>(draft.nodes.size()));
        drafts.push_back(std::move(draft));
    }
    std::sort(drafts.begin(), drafts.end(), [](const LevelDraft &a, const LevelDraft &b) {
        if (a.min_y != b.min_y) {
            return a.min_y < b.min_y;
        }
        if (a.max_y != b.max_y) {
            return a.max_y < b.max_y;
        }
        return a.first < b.first;
    });
    out.levels.reserve(drafts.size());
    for (std::size_t level = 0; level < drafts.size(); ++level) {
        JcAiGraphLevel record;
        record.nodes = std::move(drafts[level].nodes);
        record.min_y = drafts[level].min_y;
        record.max_y = drafts[level].max_y;
        record.mean_y = drafts[level].mean_y;
        for (const std::uint32_t node : record.nodes) {
            out.node_level[node] = static_cast<std::uint16_t>(level);
        }
        out.levels.push_back(std::move(record));
    }

    // 3. Cross-level graph edges, in authored (node, edge) order.
    for (std::size_t node = 0; node < count; ++node) {
        for (std::uint32_t e = 0; e < graph.nodes[node].edge_count; ++e) {
            const std::uint16_t to = graph.edges[graph.nodes[node].edge_begin + e];
            const std::uint16_t from_level = out.node_level[node];
            const std::uint16_t to_level = out.node_level[to];
            if (from_level == to_level) {
                continue;
            }
            JcAiGraphLevelLink link;
            link.from_node = static_cast<std::uint32_t>(node);
            link.to_node = to;
            link.from_level = from_level;
            link.to_level = to_level;
            link.kind = JcAiGraphLinkKind::graph_edge;
            link.length = node_distance_3d(graph.nodes[node], graph.nodes[to]);
            out.links.push_back(link);
        }
    }
    out.graph_link_count = out.links.size();

    // 4. Portal links: per portal, the nearest node of every level inside the
    // radius is linked bidirectionally with the other levels' nodes.
    for (std::size_t portal_index = 0; portal_index < portals.size(); ++portal_index) {
        const JcAiPortal &portal = portals[portal_index];
        const float radius_squared = portal.radius * portal.radius;
        std::map<std::uint16_t, std::pair<float, std::uint32_t>> representatives;
        for (std::size_t node = 0; node < count; ++node) {
            const float dx = graph.nodes[node].position.x - portal.position[0];
            const float dy = graph.nodes[node].position.y - portal.position[1];
            const float dz = graph.nodes[node].position.z - portal.position[2];
            const float distance_squared = dx * dx + dy * dy + dz * dz;
            if (distance_squared > radius_squared) {
                continue;
            }
            const std::uint16_t level = out.node_level[node];
            const auto found = representatives.find(level);
            if (found == representatives.end() ||
                std::make_pair(distance_squared, static_cast<std::uint32_t>(node)) <
                    found->second) {
                representatives[level] = {distance_squared, static_cast<std::uint32_t>(node)};
            }
        }
        std::vector<std::pair<std::uint16_t, std::uint32_t>> ordered;
        ordered.reserve(representatives.size());
        for (const auto &[level, info] : representatives) {
            ordered.emplace_back(level, info.second);
        }
        for (std::size_t a = 0; a < ordered.size(); ++a) {
            for (std::size_t b = a + 1; b < ordered.size(); ++b) {
                for (int direction = 0; direction < 2; ++direction) {
                    const auto &from = direction == 0 ? ordered[a] : ordered[b];
                    const auto &to = direction == 0 ? ordered[b] : ordered[a];
                    JcAiGraphLevelLink link;
                    link.from_node = from.second;
                    link.to_node = to.second;
                    link.from_level = from.first;
                    link.to_level = to.first;
                    link.kind = JcAiGraphLinkKind::portal;
                    link.portal = static_cast<std::uint32_t>(portal_index);
                    link.length =
                        node_distance_3d(graph.nodes[from.second], graph.nodes[to.second]);
                    out.links.push_back(link);
                }
            }
        }
    }
    out.portal_link_count = out.links.size() - out.graph_link_count;

    // 5. Canonical hash: level geometry and membership, then every link.
    std::uint64_t hash = kFnvOffsetBasis;
    hash_u64(hash, static_cast<std::uint64_t>(out.levels.size()));
    for (const JcAiGraphLevel &level : out.levels) {
        hash_f32(hash, level.min_y);
        hash_f32(hash, level.max_y);
        hash_f32(hash, level.mean_y);
        hash_u64(hash, static_cast<std::uint64_t>(level.nodes.size()));
        for (const std::uint32_t node : level.nodes) {
            hash_u32(hash, node);
        }
    }
    for (const std::uint16_t level : out.node_level) {
        hash_u32(hash, level);
    }
    hash_u64(hash, static_cast<std::uint64_t>(out.links.size()));
    for (const JcAiGraphLevelLink &link : out.links) {
        hash_u32(hash, link.from_node);
        hash_u32(hash, link.to_node);
        hash_u32(hash, link.from_level);
        hash_u32(hash, link.to_level);
        hash_u32(hash, static_cast<std::uint32_t>(link.kind));
        hash_u32(hash, link.portal);
        hash_f32(hash, link.length);
    }
    out.canonical_hash = hash;
    return JCResult<JcAiGraphLevels>::ok(std::move(out));
}

const char *jc_ai_route_status_name(JcAiRouteStatus status) noexcept {
    switch (status) {
    case JcAiRouteStatus::ok:
        return "ok";
    case JcAiRouteStatus::empty_graph:
        return "empty_graph";
    case JcAiRouteStatus::start_unreachable:
        return "start_unreachable";
    case JcAiRouteStatus::goal_unreachable:
        return "goal_unreachable";
    case JcAiRouteStatus::no_route:
        return "no_route";
    }
    return "unknown";
}

JCResult<JcAiRoute> jc_plan_ai_graph_route(const JcAiGraph &graph, const JcAiGraphLevels &levels,
                                           const std::array<float, 3> &start,
                                           const std::array<float, 3> &goal,
                                           const JcAiRouteConfig &config) {
    for (const float value : start) {
        if (!std::isfinite(value)) {
            return JCResult<JcAiRoute>::err(JCError{JCErrorCode::invalid_argument, "ai_graph_route",
                                                    0, "start position must be finite"});
        }
    }
    for (const float value : goal) {
        if (!std::isfinite(value)) {
            return JCResult<JcAiRoute>::err(JCError{JCErrorCode::invalid_argument, "ai_graph_route",
                                                    0, "goal position must be finite"});
        }
    }
    if (levels.node_level.size() != graph.nodes.size()) {
        return JCResult<JcAiRoute>::err(
            JCError{JCErrorCode::invalid_argument, "ai_graph_route", 0,
                    "level partition does not cover the graph's nodes"});
    }
    for (const JcAiGraphLevelLink &link : levels.links) {
        if (link.from_node >= graph.nodes.size() || link.to_node >= graph.nodes.size() ||
            link.from_level >= levels.levels.size() || link.to_level >= levels.levels.size()) {
            return JCResult<JcAiRoute>::err(
                JCError{JCErrorCode::invalid_argument, "ai_graph_route", 0,
                        "level link references an out-of-range node or level"});
        }
    }

    JcAiRoute route;
    const std::size_t count = graph.nodes.size();
    if (count == 0) {
        route.status = JcAiRouteStatus::empty_graph;
        route.hash = kFnvOffsetBasis;
        return JCResult<JcAiRoute>::ok(std::move(route));
    }

    const JcVec3f start_position{start[0], start[1], start[2]};
    const JcVec3f goal_position{goal[0], goal[1], goal[2]};
    const std::size_t start_node =
        graph.nearest_3d(start_position, config.max_snap_horizontal, config.max_snap_vertical);
    if (start_node == count) {
        route.status = JcAiRouteStatus::start_unreachable;
    } else {
        const std::size_t goal_node =
            graph.nearest_3d(goal_position, config.max_snap_horizontal, config.max_snap_vertical);
        if (goal_node == count) {
            route.status = JcAiRouteStatus::goal_unreachable;
        } else {
            route.start_node = static_cast<std::uint32_t>(start_node);
            route.goal_node = static_cast<std::uint32_t>(goal_node);
            const float sx = graph.nodes[start_node].position.x - start[0];
            const float sy = graph.nodes[start_node].position.y - start[1];
            const float sz = graph.nodes[start_node].position.z - start[2];
            route.start_snap = std::sqrt(sx * sx + sy * sy + sz * sz);
            const float gx = graph.nodes[goal_node].position.x - goal[0];
            const float gy = graph.nodes[goal_node].position.y - goal[1];
            const float gz = graph.nodes[goal_node].position.z - goal[2];
            route.goal_snap = std::sqrt(gx * gx + gy * gy + gz * gz);

            // Dijkstra over directed graph edges plus cross-level links.
            std::vector<std::vector<std::uint32_t>> node_links(count);
            for (std::size_t i = 0; i < levels.links.size(); ++i) {
                node_links[levels.links[i].from_node].push_back(static_cast<std::uint32_t>(i));
            }
            const float infinity = std::numeric_limits<float>::infinity();
            std::vector<float> distance(count, infinity);
            std::vector<std::uint32_t> previous(count, 0xffffffffu);
            using QueueItem = std::pair<float, std::uint32_t>;
            std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
            distance[start_node] = 0.0f;
            queue.push({0.0f, static_cast<std::uint32_t>(start_node)});
            while (!queue.empty()) {
                const auto [cost, at] = queue.top();
                queue.pop();
                if (cost > distance[at]) {
                    continue;
                }
                if (at == goal_node) {
                    break;
                }
                for (std::uint32_t e = 0; e < graph.nodes[at].edge_count; ++e) {
                    const std::uint16_t to = graph.edges[graph.nodes[at].edge_begin + e];
                    const float weight = node_distance_3d(graph.nodes[at], graph.nodes[to]) +
                                         (levels.node_level[at] != levels.node_level[to]
                                              ? config.level_change_penalty
                                              : 0.0f);
                    const float next = cost + weight;
                    if (next < distance[to]) {
                        distance[to] = next;
                        previous[to] = at;
                        queue.push({next, to});
                    }
                }
                for (const std::uint32_t link_index : node_links[at]) {
                    const JcAiGraphLevelLink &link = levels.links[link_index];
                    const float weight =
                        link.length +
                        (link.from_level != link.to_level ? config.level_change_penalty : 0.0f);
                    const float next = cost + weight;
                    if (next < distance[link.to_node]) {
                        distance[link.to_node] = next;
                        previous[link.to_node] = at;
                        queue.push({next, link.to_node});
                    }
                }
            }

            if (!(distance[goal_node] < infinity)) {
                route.status = JcAiRouteStatus::no_route;
            } else {
                route.status = JcAiRouteStatus::ok;
                route.length = distance[goal_node];
                for (std::uint32_t at = static_cast<std::uint32_t>(goal_node); at != 0xffffffffu;
                     at = previous[at]) {
                    route.nodes.push_back(at);
                    if (at == start_node) {
                        break;
                    }
                }
                std::reverse(route.nodes.begin(), route.nodes.end());

                // Legs: maximal same-level runs. Transitions record the link.
                JcAiRouteLeg leg;
                leg.level = levels.node_level[route.nodes.front()];
                leg.begin = 0;
                for (std::size_t i = 1; i < route.nodes.size(); ++i) {
                    const std::uint16_t level = levels.node_level[route.nodes[i]];
                    if (level == leg.level) {
                        leg.length += node_distance_3d(graph.nodes[route.nodes[i - 1]],
                                                       graph.nodes[route.nodes[i]]);
                        continue;
                    }
                    leg.end = static_cast<std::uint32_t>(i - 1);
                    route.legs.push_back(leg);
                    // Find the link that carried the transition (graph edge or
                    // portal); node_links preserves the stored order.
                    std::uint32_t used = 0xffffffffu;
                    for (const std::uint32_t link_index : node_links[route.nodes[i - 1]]) {
                        if (levels.links[link_index].to_node == route.nodes[i]) {
                            used = link_index;
                            break;
                        }
                    }
                    route.links_used.push_back(used);
                    leg = JcAiRouteLeg{};
                    leg.level = level;
                    leg.begin = static_cast<std::uint32_t>(i);
                }
                leg.end = static_cast<std::uint32_t>(route.nodes.size() - 1);
                route.legs.push_back(leg);
            }
        }
    }

    std::uint64_t hash = kFnvOffsetBasis;
    hash_u32(hash, static_cast<std::uint32_t>(route.status));
    hash_u32(hash, route.start_node);
    hash_u32(hash, route.goal_node);
    hash_f32(hash, route.start_snap);
    hash_f32(hash, route.goal_snap);
    hash_u64(hash, static_cast<std::uint64_t>(route.nodes.size()));
    for (const std::uint32_t node : route.nodes) {
        hash_u32(hash, node);
    }
    hash_u64(hash, static_cast<std::uint64_t>(route.legs.size()));
    for (const JcAiRouteLeg &leg : route.legs) {
        hash_u32(hash, leg.level);
        hash_u32(hash, leg.begin);
        hash_u32(hash, leg.end);
        hash_f32(hash, leg.length);
    }
    hash_u64(hash, static_cast<std::uint64_t>(route.links_used.size()));
    for (const std::uint32_t link : route.links_used) {
        hash_u32(hash, link);
    }
    hash_f32(hash, route.length);
    route.hash = hash;
    return JCResult<JcAiRoute>::ok(std::move(route));
}

} // namespace just_godot
