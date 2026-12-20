// AI navigation graph reader tests (docs/playability-plan.md W6.4).
//
// Synthetic `.spg` section streams only, so the suite is CI-safe without the
// original installation. The optional corpus check at the bottom is an opt-in
// TEST_CASE that skips itself when JC_GAME_ROOT is unset; it reads the
// installation read-only and commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/ai_graph_reader.hpp"
#include "core/jc_error.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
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
