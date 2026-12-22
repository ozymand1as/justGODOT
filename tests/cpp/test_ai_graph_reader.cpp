// AI navigation graph reader tests (docs/playability-plan.md W6.4).
//
// Synthetic `.spg` section streams only, so the suite is CI-safe without the
// original installation. The optional corpus check at the bottom is an opt-in
// TEST_CASE that skips itself when JC_GAME_ROOT is unset; it reads the
// installation read-only and commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/ai_graph_reader.hpp"
#include "core/jc_error.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

void put_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
}

void put_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
    }
}

void put_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

// One section: 12-byte NUL-padded name, u32 size, payload, zero pad to 4.
Bytes section(std::string_view name, const Bytes &payload) {
    Bytes out;
    for (std::size_t i = 0; i < 12; ++i) {
        out.push_back(i < name.size() ? static_cast<std::uint8_t>(name[i]) : 0);
    }
    put_u32(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    while (out.size() % 4 != 0) {
        out.push_back(0);
    }
    return out;
}

Bytes positions_payload() {
    Bytes out;
    const float positions[3][3] = {{0.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 10.0f}};
    for (const auto &position : positions) {
        put_f32(out, position[0]);
        put_f32(out, position[1]);
        put_f32(out, position[2]);
    }
    return out;
}

// Builds one synthetic graph. `edge_index_u16` swaps the NODE EDGEIND width
// (both widths occur in the shipped set).
Bytes synthetic_spg(bool edge_index_u16 = false) {
    Bytes out;
    const char magic[12] = {'A', 'I', '-', 'G', 'R', 'A', 'P', 'H', '-', '9', 0, 0};
    out.insert(out.end(), magic, magic + 12);
    put_u32(out, 12); // reserved

    Bytes aabbox;
    for (const float value : {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 0.5f, 0.25f, 0.125f}) {
        put_f32(aabbox, value);
    }
    const Bytes add[] = {
        section("AABBOX", aabbox),
        section("NODE POS", positions_payload()),
        section("NODE ISHIDE", {0xff, 2, 0xff}),
        section("NODE ISCROUC", {0, 1, 0}),
        section("NODE ISROAD", {0, 0, 1}),
    };
    for (const Bytes &part : add) {
        out.insert(out.end(), part.begin(), part.end());
    }
    Bytes enter;
    put_u16(enter, 2);
    Bytes hull;
    put_u16(hull, 0);
    put_u16(hull, 1);
    put_u16(hull, 2);
    Bytes edge_index;
    if (edge_index_u16) {
        put_u16(edge_index, 0);
        put_u16(edge_index, 2);
        put_u16(edge_index, 3);
    } else {
        put_u32(edge_index, 0);
        put_u32(edge_index, 2);
        put_u32(edge_index, 3);
    }
    Bytes kdtree_split;
    for (const float value : {1.5f, 2.5f, 3.5f}) {
        put_f32(kdtree_split, value);
    }
    Bytes edge_nodes;
    for (const std::uint16_t node : {1, 2, 1}) {
        put_u16(edge_nodes, node);
    }
    const Bytes tail[] = {
        section("NODE ISENTER", enter),      section("CONVEX HULL", hull),
        section("KDTREE TYPE", {1, 2, 3}),   section("KDTREE SPLIT", kdtree_split),
        section("NODE EDGEIND", edge_index), section("NODE EDGECNT", {2, 1, 0}),
        section("EDGE NODEIND", edge_nodes),
    };
    for (const Bytes &part : tail) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

// A denser synthetic graph: `count` nodes on a deterministic LCG layout, some
// cover nodes, no edges. Exercises a multi-cell grid.
Bytes dense_spg(std::size_t count) {
    Bytes out;
    const char magic[12] = {'A', 'I', '-', 'G', 'R', 'A', 'P', 'H', '-', '9', 0, 0};
    out.insert(out.end(), magic, magic + 12);
    put_u32(out, 12); // reserved

    Bytes positions;
    Bytes hide;
    Bytes crouch;
    std::uint32_t state = 0x12345678u;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return state;
    };
    for (std::size_t i = 0; i < count; ++i) {
        const float x = static_cast<float>(next() & 0xffffu) / 65535.0f * 320.0f - 160.0f;
        const float z = static_cast<float>(next() & 0xffffu) / 65535.0f * 320.0f - 160.0f;
        put_f32(positions, x);
        put_f32(positions, 0.0f);
        put_f32(positions, z);
        hide.push_back(static_cast<std::uint8_t>(i % 11 == 0 ? 3 : 0xff));
        crouch.push_back(static_cast<std::uint8_t>(i % 7 == 0 ? 1 : 0));
    }
    Bytes edge_index(count * 4, 0);
    Bytes edge_count(count, 0);
    const Bytes parts[] = {
        section("NODE POS", positions),        section("NODE ISHIDE", hide),
        section("NODE ISCROUC", crouch),       section("KDTREE TYPE", {1, 2, 3}),
        section("KDTREE SPLIT", Bytes(12, 0)), section("NODE EDGEIND", edge_index),
        section("NODE EDGECNT", edge_count),   section("EDGE NODEIND", Bytes{}),
    };
    for (const Bytes &part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// Independent linear reference: the exact scan the grid must reproduce.
struct ScanHit {
    std::size_t index = 0;
    float distance = 0.0f;
};

ScanHit linear_nearest(const JcAiGraph &graph, const JcVec3f &position) {
    ScanHit hit{graph.nodes.size(), 0.0f};
    for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
        const float dx = graph.nodes[i].position.x - position.x;
        const float dz = graph.nodes[i].position.z - position.z;
        const float distance = dx * dx + dz * dz;
        if (hit.index == graph.nodes.size() || distance < hit.distance) {
            hit = {i, distance};
        }
    }
    return hit;
}

ScanHit linear_cover(const JcAiGraph &graph, const JcVec3f &position, float max_distance) {
    ScanHit hit{graph.nodes.size(), 0.0f};
    const float max_squared = max_distance * max_distance;
    for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
        if (!graph.nodes[i].crouch && graph.nodes[i].hide == 0xff) {
            continue;
        }
        const float dx = graph.nodes[i].position.x - position.x;
        const float dz = graph.nodes[i].position.z - position.z;
        const float distance = dx * dx + dz * dz;
        if (distance > max_squared) {
            continue;
        }
        if (hit.index == graph.nodes.size() || distance < hit.distance) {
            hit = {i, distance};
        }
    }
    return hit;
}

float squared_xz(const JcAiGraph &graph, std::size_t node, const JcVec3f &position) {
    if (node >= graph.nodes.size()) {
        return 0.0f;
    }
    const float dx = graph.nodes[node].position.x - position.x;
    const float dz = graph.nodes[node].position.z - position.z;
    return dx * dx + dz * dz;
}

bool same_bits(float first, float second) {
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::memcpy(&a, &first, sizeof(a));
    std::memcpy(&b, &second, sizeof(b));
    return a == b;
}

// Deterministic query cloud: node positions, an LCG cloud around the bbox and
// far points outside it.
std::vector<JcVec3f> query_cloud(const JcAiGraph &graph, std::size_t limit) {
    std::vector<JcVec3f> queries;
    const std::size_t stride =
        std::max<std::size_t>(1, graph.nodes.size() / std::max<std::size_t>(1, limit));
    for (std::size_t i = 0; i < graph.nodes.size() && queries.size() < limit; i += stride) {
        queries.push_back(graph.nodes[i].position);
    }
    JcVec3f minimum{};
    JcVec3f maximum{};
    if (!graph.nodes.empty()) {
        minimum = graph.nodes.front().position;
        maximum = minimum;
        for (const JcAiGraphNode &node : graph.nodes) {
            minimum.x = std::min(minimum.x, node.position.x);
            minimum.z = std::min(minimum.z, node.position.z);
            maximum.x = std::max(maximum.x, node.position.x);
            maximum.z = std::max(maximum.z, node.position.z);
        }
    }
    std::uint32_t state = 0x9e3779b9u;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<float>(state & 0xffffu) / 65535.0f;
    };
    const float span_x = std::max(1.0f, maximum.x - minimum.x);
    const float span_z = std::max(1.0f, maximum.z - minimum.z);
    for (int i = 0; i < 32; ++i) {
        queries.push_back({minimum.x - span_x * 0.25f + next() * span_x * 1.5f, 0.0f,
                           minimum.z - span_z * 0.25f + next() * span_z * 1.5f});
    }
    queries.push_back({100000.0f, 0.0f, -100000.0f});
    queries.push_back({-100000.0f, 0.0f, 100000.0f});
    return queries;
}

bool has_spg_extension(std::string_view name) {
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    std::string extension(name.substr(dot));
    for (char &character : extension) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return extension == ".spg";
}

} // namespace

TEST_CASE("spg: synthetic navigation graph decodes nodes, edges and flags", "[spg]") {
    const Bytes bytes = synthetic_spg();
    auto parsed = jc_parse_ai_graph(span_of(bytes), "synthetic.spg");
    REQUIRE(parsed);
    const JcAiGraph &graph = parsed.value();
    REQUIRE(graph.nodes.size() == 3);
    CHECK(graph.edges.size() == 3);
    CHECK(graph.hull.size() == 3);
    CHECK(graph.enter_count == 1);
    CHECK(graph.hide_count == 1);
    CHECK(graph.crouch_count == 1);
    CHECK(graph.road_count == 1);
    CHECK(graph.bbox_min.x == 1.0f);
    CHECK(graph.bbox_max.z == 6.0f);
    CHECK(graph.bbox_extra[2] == 0.125f);
    CHECK(graph.kdtree_type.size() == 3);
    CHECK(graph.kdtree_split.size() == 12);
    CHECK(graph.nodes[0].edge_begin == 0u);
    CHECK(graph.nodes[0].edge_count == 2u);
    CHECK(graph.nodes[1].edge_begin == 2u);
    CHECK(graph.nodes[1].edge_count == 1u);
    CHECK(graph.nodes[2].edge_begin == 3u);
    CHECK(graph.nodes[2].edge_count == 0u);
    CHECK(graph.nodes[0].hide == 0xff);
    CHECK(graph.nodes[1].hide == 2);
    CHECK(graph.nodes[1].crouch);
    CHECK(graph.nodes[2].road);
    CHECK(graph.nodes[2].enter);
    CHECK(graph.hull[2] == 2);
}

TEST_CASE("spg: the u16 NODE EDGEIND variant decodes identically", "[spg]") {
    auto wide = jc_parse_ai_graph(span_of(synthetic_spg(false)), "wide.spg");
    auto narrow = jc_parse_ai_graph(span_of(synthetic_spg(true)), "narrow.spg");
    REQUIRE(wide);
    REQUIRE(narrow);
    REQUIRE(narrow.value().nodes.size() == wide.value().nodes.size());
    for (std::size_t i = 0; i < wide.value().nodes.size(); ++i) {
        CHECK(narrow.value().nodes[i].edge_begin == wide.value().nodes[i].edge_begin);
        CHECK(narrow.value().nodes[i].edge_count == wide.value().nodes[i].edge_count);
    }
    CHECK(narrow.value().edges == wide.value().edges);
}

TEST_CASE("spg: nearest, cover and deterministic edge selection", "[spg]") {
    auto parsed = jc_parse_ai_graph(span_of(synthetic_spg()), "synthetic.spg");
    REQUIRE(parsed);
    const JcAiGraph &graph = parsed.value();
    CHECK(graph.nearest({9.0f, 0.0f, 1.0f}) == 1u);
    CHECK(graph.nearest({1000.0f, 0.0f, 0.0f}) == 1u); // nearest of the far point
    CHECK(graph.nearest_cover({9.0f, 0.0f, 1.0f}, 10.0f) == 1u);
    CHECK(graph.nearest_cover({100.0f, 0.0f, 100.0f}, 1.0f) == graph.nodes.size());
    CHECK(graph.next_edge(0, 0) == 1u);
    CHECK(graph.next_edge(0, 1) == 2u);
    CHECK(graph.next_edge(0, 2) == 1u); // salt wraps deterministically
    CHECK(graph.next_edge(2, 0) == 2u); // no outgoing edges: the node itself
    JcAiGraph shifted = graph;
    shifted.translate({-5.0f, 1.0f, 2.0f});
    CHECK(shifted.nodes[0].position.x == -5.0f);
    CHECK(shifted.nodes[0].position.y == 1.0f);
    CHECK(shifted.bbox_min.x == -4.0f);
}

TEST_CASE("spg: the native grid returns exactly the linear scan results", "[spg]") {
    auto parsed = jc_parse_ai_graph(span_of(dense_spg(257)), "dense.spg");
    REQUIRE(parsed);
    const JcAiGraph &graph = parsed.value();
    REQUIRE(graph.nodes.size() == 257);
    REQUIRE_FALSE(graph.spatial_index.empty());
    CHECK(graph.spatial_index.items.size() == graph.nodes.size());
    CHECK(graph.spatial_index.cell_begin.size() ==
          static_cast<std::size_t>(graph.spatial_index.width) * graph.spatial_index.height + 1);
    CHECK(graph.spatial_index.cell_begin.front() == 0u);
    CHECK(graph.spatial_index.cell_begin.back() == graph.spatial_index.items.size());
    // Every node is indexed exactly once.
    std::vector<std::uint32_t> seen(graph.nodes.size(), 0);
    for (const std::uint32_t item : graph.spatial_index.items) {
        REQUIRE(item < seen.size());
        ++seen[item];
    }
    for (std::size_t i = 0; i < seen.size(); ++i) {
        INFO("node " << i);
        CHECK(seen[i] == 1u);
    }

    const std::vector<JcVec3f> queries = query_cloud(graph, 257);
    REQUIRE(!queries.empty());
    for (const JcVec3f &query : queries) {
        const ScanHit linear = linear_nearest(graph, query);
        const std::size_t grid = graph.nearest(query);
        CHECK(grid == linear.index);
        CHECK(same_bits(squared_xz(graph, grid, query), linear.distance));
        CHECK(graph.nearest(query) == grid); // repeat is bit-identical
        for (const float radius : {0.0f, 2.0f, 10.0f, 50.0f, 1000.0f}) {
            INFO("radius " << radius);
            const ScanHit cover = linear_cover(graph, query, radius);
            const std::size_t cover_grid = graph.nearest_cover(query, radius);
            CHECK(cover_grid == cover.index);
            CHECK(same_bits(squared_xz(graph, cover_grid, query), cover.distance));
        }
    }
}

TEST_CASE("spg: the native grid is deterministic and follows translate", "[spg]") {
    const Bytes bytes = dense_spg(129);
    auto first = jc_parse_ai_graph(span_of(bytes), "dense.spg");
    auto second = jc_parse_ai_graph(span_of(bytes), "dense.spg");
    REQUIRE(first);
    REQUIRE(second);
    const JcAiSpatialIndex &a = first.value().spatial_index;
    const JcAiSpatialIndex &b = second.value().spatial_index;
    CHECK(a.origin.x == b.origin.x);
    CHECK(a.origin.z == b.origin.z);
    CHECK(same_bits(a.cell_size, b.cell_size));
    CHECK(a.width == b.width);
    CHECK(a.height == b.height);
    CHECK(a.cell_begin == b.cell_begin);
    CHECK(a.items == b.items);
    const std::vector<JcVec3f> queries = query_cloud(first.value(), 129);
    for (const JcVec3f &query : queries) {
        CHECK(first.value().nearest(query) == second.value().nearest(query));
    }

    // A uniform shift moves the grid extent with the nodes; the refilled
    // buckets must still match the linear scan on the shifted graph.
    JcAiGraph shifted = first.value();
    shifted.translate({-40.0f, 5.0f, 17.0f});
    CHECK(shifted.spatial_index.origin.x == a.origin.x - 40.0f);
    CHECK(shifted.spatial_index.origin.z == a.origin.z + 17.0f);
    for (const JcVec3f &query : queries) {
        const JcVec3f moved{query.x - 40.0f, query.y + 5.0f, query.z + 17.0f};
        const ScanHit linear = linear_nearest(shifted, moved);
        CHECK(shifted.nearest(moved) == linear.index);
        CHECK(same_bits(squared_xz(shifted, shifted.nearest(moved), moved), linear.distance));
    }
}

TEST_CASE("spg: canonical and kdtree hashes are deterministic", "[spg]") {
    auto first = jc_parse_ai_graph(span_of(synthetic_spg()), "synthetic.spg");
    auto second = jc_parse_ai_graph(span_of(synthetic_spg()), "other-name.spg");
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first.value().canonical_hash() == second.value().canonical_hash());
    CHECK(first.value().kdtree_hash() == second.value().kdtree_hash());
    JcAiGraph changed = first.value();
    changed.kdtree_type.push_back(9);
    CHECK(changed.kdtree_hash() != first.value().kdtree_hash());
    CHECK(changed.canonical_hash() != first.value().canonical_hash());
    changed = first.value();
    changed.nodes[0].position.x = 0.5f;
    CHECK(changed.canonical_hash() != first.value().canonical_hash());
}

TEST_CASE("spg: malformed payloads are structured errors", "[spg]") {
    Bytes bad_magic = synthetic_spg();
    bad_magic[0] = 'X';
    auto first = jc_parse_ai_graph(span_of(bad_magic), "bad.spg");
    REQUIRE_FALSE(first);
    CHECK(first.error().code == JCErrorCode::malformed);

    // A section that claims more bytes than the payload holds.
    Bytes truncated = synthetic_spg();
    truncated.resize(truncated.size() - 4);
    auto second = jc_parse_ai_graph(span_of(truncated), "truncated.spg");
    REQUIRE_FALSE(second);
    CHECK(second.error().code == JCErrorCode::malformed);

    // EDGE NODEIND pointing past the node count.
    Bytes bad_edge;
    const char magic[12] = {'A', 'I', '-', 'G', 'R', 'A', 'P', 'H', '-', '9', 0, 0};
    bad_edge.insert(bad_edge.end(), magic, magic + 12);
    put_u32(bad_edge, 12);
    const Bytes parts[] = {
        section("NODE POS", positions_payload()),
        section("NODE EDGEIND", Bytes{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}),
        section("NODE EDGECNT", {1, 0, 0}),
        section("EDGE NODEIND", Bytes{99, 0}),
    };
    for (const Bytes &part : parts) {
        bad_edge.insert(bad_edge.end(), part.begin(), part.end());
    }
    auto third = jc_parse_ai_graph(span_of(bad_edge), "edge.spg");
    REQUIRE_FALSE(third);
    CHECK(third.error().code == JCErrorCode::malformed);

    // An empty payload is rejected as too short.
    auto fourth = jc_parse_ai_graph(std::span<const std::uint8_t>{}, "empty.spg");
    REQUIRE_FALSE(fourth);
    CHECK(fourth.error().code == JCErrorCode::malformed);
}

TEST_CASE("spg: the shipped A1M1 beach graph has 498 nodes and 2866 edges", "[spg][corpus]") {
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
    REQUIRE(reader);
    const auto matches = reader.value().find_entries("st_sea_puertoprimobeach.spg");
    REQUIRE(!matches.empty());
    auto bytes = reader.value().read_entry(matches.front().record, "st_sea_puertoprimobeach.spg");
    REQUIRE(bytes);
    auto graph = jc_parse_ai_graph(std::span<const std::uint8_t>(bytes.value()),
                                   "st_sea_puertoprimobeach.spg");
    REQUIRE(graph);
    CHECK(graph.value().nodes.size() == 498u);
    CHECK(graph.value().edges.size() == 2866u);
    CHECK(!graph.value().hull.empty());
    INFO("enter=" << graph.value().enter_count << " hide=" << graph.value().hide_count << " crouch="
                  << graph.value().crouch_count << " road=" << graph.value().road_count);
    CHECK(graph.value().enter_count + graph.value().hide_count + graph.value().crouch_count +
              graph.value().road_count >
          0);
    // Hash stability across two independent parses of the same payload.
    auto again = jc_parse_ai_graph(std::span<const std::uint8_t>(bytes.value()),
                                   "st_sea_puertoprimobeach.spg");
    REQUIRE(again);
    CHECK(again.value().canonical_hash() == graph.value().canonical_hash());
    CHECK(again.value().kdtree_hash() == graph.value().kdtree_hash());
}

// Shipped `.spg` payloads are bundles: one or more complete AI-GRAPH blobs back
// to back (sp_gen_camp2.spg carries 7). The reader's unit is one graph payload,
// so the corpus gate splits at validated magic boundaries and checks every blob.
std::vector<std::span<const std::uint8_t>> spg_blobs(std::span<const std::uint8_t> payload) {
    std::vector<std::size_t> starts;
    for (std::size_t offset = 0; offset + 16 <= payload.size(); offset += 4) {
        if (std::memcmp(payload.data() + offset, "AI-GRAPH-", 9) != 0) {
            continue;
        }
        std::uint32_t reserved = 0;
        std::memcpy(&reserved, payload.data() + offset + 12, sizeof(reserved));
        if (reserved == 12) {
            starts.push_back(offset);
        }
    }
    std::vector<std::span<const std::uint8_t>> blobs;
    if (starts.empty()) {
        blobs.push_back(payload);
        return blobs;
    }
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const std::size_t begin = starts[i];
        const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : payload.size();
        blobs.push_back(payload.subspan(begin, end - begin));
    }
    return blobs;
}

// True for the shipped empty graphs: a NODE POS section with no nodes (the
// reader rejects a zero-node graph, as does the reference).
bool has_empty_node_pos(std::span<const std::uint8_t> payload) {
    std::size_t offset = 16;
    while (offset + 16 <= payload.size()) {
        char name[13] = {};
        std::memcpy(name, payload.data() + offset, 12);
        std::uint32_t size = 0;
        std::memcpy(&size, payload.data() + offset + 12, sizeof(size));
        if (std::string_view(name) == "NODE POS" && size == 0) {
            return true;
        }
        offset = offset + 16 + size;
        offset = (offset + 3) & ~static_cast<std::size_t>(3);
    }
    return false;
}

// Every shipped `.spg` graph blob: the native grid must return exactly what
// the linear scan returns (same node id, same squared distance bits), the index
// must be a permutation of the nodes and a second parse must reproduce it.
// Timing is reported, not asserted: it is a measurement, not a release gate.
TEST_CASE("corpus: every shipped .spg grid query equals the linear scan", "[spg][corpus]") {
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
    REQUIRE(reader);

    std::size_t files = 0;
    std::size_t graphs = 0;
    std::size_t empty_graphs = 0;
    std::size_t nodes_total = 0;
    std::size_t queries_total = 0;
    std::size_t cover_comparisons = 0;
    std::size_t mismatches = 0;
    double nearest_linear_ms = 0.0;
    double nearest_grid_ms = 0.0;
    double cover_linear_ms = 0.0;
    double cover_grid_ms = 0.0;
    std::vector<std::string> first_failures;
    const auto note = [&first_failures](const std::string &failure) {
        if (first_failures.size() < 8) {
            first_failures.push_back(failure);
        }
    };

    const auto check_graph = [&](std::span<const std::uint8_t> payload, const std::string &source) {
        auto parsed = jc_parse_ai_graph(payload, source);
        if (!parsed) {
            if (has_empty_node_pos(payload)) {
                ++empty_graphs; // shipped placeholder with no nodes
                return;
            }
            ++mismatches;
            note(source + ": " + parsed.error().format());
            return;
        }
        const JcAiGraph &graph = parsed.value();
        ++graphs;
        nodes_total += graph.nodes.size();

        const JcAiSpatialIndex &index = graph.spatial_index;
        bool structure_ok =
            index.items.size() == graph.nodes.size() && !index.cell_begin.empty() &&
            index.cell_begin.size() == static_cast<std::size_t>(index.width) * index.height + 1 &&
            index.cell_begin.front() == 0u && index.cell_begin.back() == index.items.size();
        std::vector<std::uint8_t> seen(graph.nodes.size(), 0);
        for (const std::uint32_t item : index.items) {
            if (item >= seen.size() || seen[item] != 0) {
                structure_ok = false;
                break;
            }
            seen[item] = 1;
        }
        for (const std::uint8_t count : seen) {
            if (count != 1) {
                structure_ok = false;
            }
        }
        // Determinism: a second parse of the same bytes builds the same
        // buckets and metadata.
        auto again = jc_parse_ai_graph(payload, source);
        if (!again) {
            structure_ok = false;
        } else {
            const JcAiSpatialIndex &other = again.value().spatial_index;
            structure_ok = structure_ok && other.origin.x == index.origin.x &&
                           other.origin.z == index.origin.z &&
                           same_bits(other.cell_size, index.cell_size) &&
                           other.width == index.width && other.height == index.height &&
                           other.cell_begin == index.cell_begin && other.items == index.items;
        }
        if (!structure_ok) {
            ++mismatches;
            note(source + ": spatial index structure or determinism");
        }

        const std::vector<JcVec3f> queries = query_cloud(graph, 96);
        queries_total += queries.size();
        std::vector<ScanHit> expected(queries.size());
        std::vector<ScanHit> measured(queries.size());
        const auto linear_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < queries.size(); ++i) {
            expected[i] = linear_nearest(graph, queries[i]);
        }
        const auto linear_end = std::chrono::steady_clock::now();
        const auto grid_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < queries.size(); ++i) {
            const std::size_t got = graph.nearest(queries[i]);
            measured[i] = {got, squared_xz(graph, got, queries[i])};
        }
        const auto grid_end = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < queries.size(); ++i) {
            if (measured[i].index != expected[i].index ||
                !same_bits(measured[i].distance, expected[i].distance)) {
                ++mismatches;
                note(source + ": nearest mismatch");
            }
        }
        nearest_linear_ms +=
            std::chrono::duration<double, std::milli>(linear_end - linear_start).count();
        nearest_grid_ms += std::chrono::duration<double, std::milli>(grid_end - grid_start).count();

        const float extent =
            static_cast<float>(std::max(index.width, index.height)) * index.cell_size;
        for (const float radius : {0.0f, index.cell_size, extent * 0.25f, extent}) {
            const auto cover_linear_start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < queries.size(); ++i) {
                expected[i] = linear_cover(graph, queries[i], radius);
            }
            const auto cover_linear_end = std::chrono::steady_clock::now();
            const auto cover_grid_start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < queries.size(); ++i) {
                const std::size_t got = graph.nearest_cover(queries[i], radius);
                measured[i] = {got, squared_xz(graph, got, queries[i])};
            }
            const auto cover_grid_end = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < queries.size(); ++i) {
                if (measured[i].index != expected[i].index ||
                    !same_bits(measured[i].distance, expected[i].distance)) {
                    ++mismatches;
                    note(source + ": nearest_cover mismatch");
                }
                ++cover_comparisons;
            }
            cover_linear_ms +=
                std::chrono::duration<double, std::milli>(cover_linear_end - cover_linear_start)
                    .count();
            cover_grid_ms +=
                std::chrono::duration<double, std::milli>(cover_grid_end - cover_grid_start)
                    .count();
        }
    };

    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value()) {
            continue;
        }
        // Entry tables are bounded reads; only records that carry a `.spg`
        // entry are read in full.
        auto listed = reader.value().list_sarc(record);
        REQUIRE(listed);
        bool carries_spg = false;
        for (const SarcEntry &entry : listed.value()) {
            if (entry.size > 0 && has_spg_extension(entry.name)) {
                carries_spg = true;
                break;
            }
        }
        if (!carries_spg) {
            continue;
        }
        auto sarc = reader.value().read_sarc(record);
        REQUIRE(sarc);
        for (const SarcEntry &entry : sarc.value().entries()) {
            if (entry.size == 0 || !has_spg_extension(entry.name)) {
                continue;
            }
            ++files;
            const std::span<const std::uint8_t> payload = sarc.value().entry_data(entry.index);
            const std::vector<std::span<const std::uint8_t>> blobs = spg_blobs(payload);
            for (std::size_t blob = 0; blob < blobs.size(); ++blob) {
                check_graph(blobs[blob], "sarc:" + std::to_string(record.id) + "/" + entry.name +
                                             "#" + std::to_string(blob));
            }
        }
    }

    std::string failure_report;
    for (const std::string &failure : first_failures) {
        failure_report += failure + "\n";
    }
    INFO("files: " << files << ", graphs: " << graphs << ", empty graphs: " << empty_graphs
                   << ", nodes: " << nodes_total << ", queries: " << queries_total
                   << ", cover comparisons: " << cover_comparisons);
    INFO("nearest: linear " << nearest_linear_ms << " ms, grid " << nearest_grid_ms << " ms");
    INFO("nearest_cover: linear " << cover_linear_ms << " ms, grid " << cover_grid_ms << " ms");
    INFO("failures:\n" << failure_report);
    REQUIRE(files > 0);
    REQUIRE(graphs > 0);
    REQUIRE(mismatches == 0);
}

// --- Multi-level navigation (gate navigation.interior_ceiling, W14.22) -------

namespace {

// Builds a graph from node positions and (from, to) edges. Edges are grouped
// by source node in node order; within a node the input order is kept.
JcAiGraph nav_graph(const std::vector<std::array<float, 3>> &positions,
                    const std::vector<std::pair<std::uint16_t, std::uint16_t>> &edges) {
    JcAiGraph graph;
    graph.nodes.resize(positions.size());
    for (std::size_t i = 0; i < positions.size(); ++i) {
        graph.nodes[i].position = {positions[i][0], positions[i][1], positions[i][2]};
    }
    for (std::size_t node = 0; node < positions.size(); ++node) {
        graph.nodes[node].edge_begin = static_cast<std::uint32_t>(graph.edges.size());
        for (const auto &[from, to] : edges) {
            if (from == node) {
                graph.edges.push_back(to);
                ++graph.nodes[node].edge_count;
            }
        }
    }
    graph.rebuild_spatial_index();
    return graph;
}

// Two floors (y=0, y=5), each a pair of nodes, joined by one stair edge 1 -> 2.
JcAiGraph two_floor_graph() {
    return nav_graph(
        {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 5.0f, 0.0f}, {1.0f, 5.0f, 0.0f}},
        {{0, 1}, {1, 2}, {2, 3}});
}

} // namespace

TEST_CASE("spg: a bundled payload decodes every AI-GRAPH blob", "[spg]") {
    Bytes bundle = synthetic_spg(false);
    const Bytes second = synthetic_spg(true);
    bundle.insert(bundle.end(), second.begin(), second.end());

    const auto parsed = jc_parse_ai_graph_bundle(bundle, "bundle");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().size() == 2);
    const auto first = jc_parse_ai_graph(
        std::span<const std::uint8_t>(bundle.data(),
                                      second.size() == 0 ? 0 : bundle.size() - second.size()),
        "first");
    const auto last = jc_parse_ai_graph(second, "last");
    REQUIRE(first.has_value());
    REQUIRE(last.has_value());
    REQUIRE(parsed.value()[0].canonical_hash() == first.value().canonical_hash());
    REQUIRE(parsed.value()[1].canonical_hash() == last.value().canonical_hash());

    const std::vector<std::uint8_t> no_magic{1, 2, 3, 4};
    const auto rejected = jc_parse_ai_graph_bundle(no_magic, "bundle");
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::malformed);
}

TEST_CASE("spg: 3D snapping picks the node on the queried floor", "[spg]") {
    // Same XZ, 10 m apart: an XZ-only query cannot tell the floors apart.
    const JcAiGraph graph = nav_graph({{0.0f, 0.0f, 0.0f}, {0.0f, 10.0f, 0.0f}}, {});
    REQUIRE(graph.nearest({0.4f, 0.0f, 0.4f}) == 0); // XZ-only: always the lower index
    REQUIRE(graph.nearest_3d({0.4f, 0.2f, 0.4f}, 5.0f, 8.0f) == 0);
    REQUIRE(graph.nearest_3d({0.4f, 9.8f, 0.4f}, 5.0f, 8.0f) == 1);
    REQUIRE(graph.nearest_3d({0.0f, 5.0f, 0.0f}, 5.0f, 2.0f) == graph.nodes.size());
}

TEST_CASE("spg: the level partition splits stacked floors and keeps stair links", "[spg]") {
    const JcAiGraph graph = two_floor_graph();
    const auto partitioned = jc_partition_ai_graph_levels(graph);
    REQUIRE(partitioned.has_value());
    const JcAiGraphLevels &levels = partitioned.value();
    REQUIRE(levels.levels.size() == 2);
    REQUIRE(levels.node_level == std::vector<std::uint16_t>{0, 0, 1, 1});
    REQUIRE(levels.levels[0].nodes == std::vector<std::uint32_t>{0, 1});
    REQUIRE(levels.levels[1].nodes == std::vector<std::uint32_t>{2, 3});
    REQUIRE(levels.levels[0].mean_y == 0.0f);
    REQUIRE(levels.levels[1].mean_y == 5.0f);
    REQUIRE(levels.graph_link_count == 1);
    REQUIRE(levels.portal_link_count == 0);
    REQUIRE(levels.links.size() == 1);
    REQUIRE(levels.links[0].from_node == 1);
    REQUIRE(levels.links[0].to_node == 2);
    REQUIRE(levels.links[0].kind == JcAiGraphLinkKind::graph_edge);
    REQUIRE(levels.links[0].length == Catch::Approx(std::sqrt(1.0f + 25.0f)));

    const auto again = jc_partition_ai_graph_levels(graph);
    REQUIRE(again.has_value());
    REQUIRE(again.value().canonical_hash == levels.canonical_hash);

    JcAiGraphLevelConfig wide;
    wide.max_level_step = 6.0f;
    const auto merged = jc_partition_ai_graph_levels(graph, {}, wide);
    REQUIRE(merged.has_value());
    REQUIRE(merged.value().levels.size() == 1);
    REQUIRE(merged.value().links.empty());
}

TEST_CASE("spg: the route planner crosses levels deterministically", "[spg]") {
    const JcAiGraph graph = two_floor_graph();
    const auto levels = jc_partition_ai_graph_levels(graph);
    REQUIRE(levels.has_value());

    const auto planned =
        jc_plan_ai_graph_route(graph, levels.value(), {0.1f, 0.1f, 0.1f}, {1.1f, 5.1f, 0.1f});
    REQUIRE(planned.has_value());
    const JcAiRoute &route = planned.value();
    REQUIRE(route.status == JcAiRouteStatus::ok);
    REQUIRE(route.start_node == 0);
    REQUIRE(route.goal_node == 3);
    REQUIRE(route.nodes == std::vector<std::uint32_t>{0, 1, 2, 3});
    REQUIRE(route.legs.size() == 2);
    REQUIRE(route.legs[0].level == 0);
    REQUIRE(route.legs[0].begin == 0);
    REQUIRE(route.legs[0].end == 1);
    REQUIRE(route.legs[1].level == 1);
    REQUIRE(route.legs[1].begin == 2);
    REQUIRE(route.legs[1].end == 3);
    REQUIRE(route.links_used.size() == 1);
    REQUIRE(route.links_used[0] == 0);
    REQUIRE(route.length == Catch::Approx(2.0f + std::sqrt(1.0f + 25.0f)));

    const auto repeat =
        jc_plan_ai_graph_route(graph, levels.value(), {0.1f, 0.1f, 0.1f}, {1.1f, 5.1f, 0.1f});
    REQUIRE(repeat.has_value());
    REQUIRE(repeat.value().hash == route.hash);
    REQUIRE(repeat.value().nodes == route.nodes);

    // A level change is charged the configured penalty exactly once here.
    JcAiRouteConfig penalized;
    penalized.level_change_penalty = 10.0f;
    const auto with_penalty = jc_plan_ai_graph_route(graph, levels.value(), {0.1f, 0.1f, 0.1f},
                                                     {1.1f, 5.1f, 0.1f}, penalized);
    REQUIRE(with_penalty.has_value());
    REQUIRE(with_penalty.value().length == Catch::Approx(route.length + 10.0f));

    const auto snapped_wrong =
        jc_plan_ai_graph_route(graph, levels.value(), {50.0f, 0.0f, 0.0f}, {1.1f, 5.1f, 0.1f});
    REQUIRE(snapped_wrong.has_value());
    REQUIRE(snapped_wrong.value().status == JcAiRouteStatus::start_unreachable);

    // An island with no edge: snapped, but unreachable.
    const JcAiGraph island = nav_graph({{0.0f, 0.0f, 0.0f}, {100.0f, 0.0f, 0.0f}}, {});
    const auto island_levels = jc_partition_ai_graph_levels(island);
    REQUIRE(island_levels.has_value());
    const auto unreachable = jc_plan_ai_graph_route(island, island_levels.value(),
                                                    {0.1f, 0.0f, 0.1f}, {100.1f, 0.0f, 0.1f});
    REQUIRE(unreachable.has_value());
    REQUIRE(unreachable.value().status == JcAiRouteStatus::no_route);
}

TEST_CASE("spg: a teleport portal links levels the edges do not join", "[spg]") {
    // Two floors, each its own pair, no stair edge between them.
    const JcAiGraph graph = nav_graph(
        {{0.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, {0.0f, 5.0f, 0.0f}, {10.0f, 5.0f, 0.0f}},
        {{0, 1}, {2, 3}});
    const auto no_portal = jc_partition_ai_graph_levels(graph);
    REQUIRE(no_portal.has_value());
    REQUIRE(no_portal.value().links.empty());
    const auto blocked =
        jc_plan_ai_graph_route(graph, no_portal.value(), {0.1f, 0.0f, 0.1f}, {0.1f, 5.0f, 0.1f});
    REQUIRE(blocked.has_value());
    REQUIRE(blocked.value().status == JcAiRouteStatus::no_route);

    const std::vector<JcAiPortal> portals = {{{5.0f, 2.5f, 0.0f}, 6.0f}};
    const auto with_portal = jc_partition_ai_graph_levels(graph, portals);
    REQUIRE(with_portal.has_value());
    REQUIRE(with_portal.value().portal_link_count == 2);
    REQUIRE(with_portal.value().graph_link_count == 0);
    REQUIRE(with_portal.value().links[0].kind == JcAiGraphLinkKind::portal);
    REQUIRE(with_portal.value().links[0].portal == 0);
    REQUIRE(with_portal.value().links[0].from_level == 0);
    REQUIRE(with_portal.value().links[0].to_level == 1);
    REQUIRE(with_portal.value().links[1].from_level == 1);
    REQUIRE(with_portal.value().links[1].to_level == 0);

    const auto planned =
        jc_plan_ai_graph_route(graph, with_portal.value(), {0.1f, 0.0f, 0.1f}, {0.1f, 5.0f, 0.1f});
    REQUIRE(planned.has_value());
    REQUIRE(planned.value().status == JcAiRouteStatus::ok);
    REQUIRE(planned.value().legs.size() == 2);
    REQUIRE(planned.value().links_used.size() == 1);
    REQUIRE(planned.value().links_used[0] == 0);
}
