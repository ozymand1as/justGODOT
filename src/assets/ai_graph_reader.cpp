#include "assets/ai_graph_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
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

} // namespace just_godot
