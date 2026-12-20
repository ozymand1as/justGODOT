#include "assets/ai_graph_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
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
}

std::size_t JcAiGraph::nearest(const JcVec3f &position) const noexcept {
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
    std::size_t best = nodes.size();
    float best_distance = 0.0f;
    const float max_squared = max_distance * max_distance;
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
    return JCResult<JcAiGraph>::ok(std::move(out));
}

} // namespace just_godot
