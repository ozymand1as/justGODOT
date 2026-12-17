// World assembler planning-seam tests (M3 beach frame): the `.blo` transform
// transpose, per-record placement decisions, reason trails and the scene
// hash, exercised without a running Godot. The fixtures are synthetic bytes
// only (CI-safe, no original assets); layouts follow
// docs/decoding-reference.md sections 2.1/2.2/2.4/2.5 and mirror the fixture
// builders in test_blo_reader.cpp, test_lod_reader.cpp and
// test_mesh_bridge.cpp. The Godot-facing half of the assembler (scene nodes,
// camera, materials) is covered by the extension smoke test.
//
// world_assembler.cpp also contains the Godot-facing JCWorldAssembler class;
// these tests link godot-cpp but only call the pure planning functions. Any
// Godot Variant call without a running engine would crash, so none is made
// here.

#include "assets/rbm_model_reader.hpp"
#include "extension/world_assembler.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u8(Bytes &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(Bytes &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

void put_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

void put_raw(Bytes &out, std::span<const std::uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// --- `.blo` fixture builders (docs section 2.5 layout) ----------------------

// The 5-byte transform marker (Matrix4x3 id 0x0acaeff1 + variant type 8).
void put_marker(Bytes &out) {
    put_u8(out, 0xb1);
    put_u8(out, 0xef);
    put_u8(out, 0xca);
    put_u8(out, 0x0a);
    put_u8(out, 0x08);
}

// Marker + 12 floats: row-major basis[9] then translation[3].
void put_transform(Bytes &out, const std::array<float, 9> &basis,
                   const std::array<float, 3> &translation) {
    put_marker(out);
    for (float value : basis)
        put_f32(out, value);
    for (float value : translation)
        put_f32(out, value);
}

// A top-level record: tag + instance_id + node tag + flags + transform + prop.
// When this is the first thing written, its first nine bytes double as the
// file header (tag + header_hash == instance_id), matching shipped files.
void put_top_level(Bytes &out, std::uint32_t instance_id, std::uint16_t flags,
                   const std::array<float, 9> &basis, const std::array<float, 3> &translation,
                   std::span<const std::uint8_t> property) {
    put_u8(out, 0x01);
    put_u8(out, 0x04);
    put_u8(out, 0x00);
    put_u8(out, 0x01);
    put_u8(out, 0x00);
    put_u32(out, instance_id);
    put_u8(out, 0x01);
    put_u8(out, 0x05);
    put_u8(out, 0x00);
    put_u16(out, flags);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// A nested record with the common prefix: node tag + flags + child tag +
// before-marker tag + transform + property.
void put_nested(Bytes &out, std::uint16_t flags, std::uint32_t child_tag,
                std::span<const std::uint8_t> before_marker, const std::array<float, 9> &basis,
                const std::array<float, 3> &translation, std::span<const std::uint8_t> property) {
    put_u8(out, 0x01);
    put_u8(out, 0x05);
    put_u8(out, 0x00);
    put_u16(out, flags);
    put_u32(out, child_tag);
    put_raw(out, before_marker);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// String form 1: 03 <u16 len> <text>.
void put_string_form1(Bytes &out, std::string_view text) {
    put_u8(out, 0x03);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// The instance-tree terminator: 01 03 00 04 00 "inst".
void put_inst_terminator(Bytes &out) {
    put_u8(out, 0x01);
    put_u8(out, 0x03);
    put_u8(out, 0x00);
    put_u16(out, 4);
    out.insert(out.end(), {'i', 'n', 's', 't'});
}

std::array<float, 9> identity_basis() {
    return {1, 0, 0, 0, 1, 0, 0, 0, 1};
}

// --- `.lod` fixture builder (plain text lines, docs section 2.3) ------------

Bytes lod_text(std::vector<std::string_view> levels) {
    Bytes bytes;
    for (std::string_view level : levels) {
        bytes.insert(bytes.end(), level.begin(), level.end());
        bytes.push_back('\n');
    }
    return bytes;
}

// --- `.rbm` fixture builders (docs sections 2.1/2.2 layout) -----------------

constexpr std::array<std::array<float, 3>, 4> kQuad = {{
    {0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f},
    {1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f},
}};

constexpr std::array<std::array<float, 3>, 8> kCube = {{
    {0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f},
    {1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f},
    {0.0f, 0.0f, 1.0f},
    {1.0f, 0.0f, 1.0f},
    {1.0f, 1.0f, 1.0f},
    {0.0f, 1.0f, 1.0f},
}};

// Outward CCW in right-handed space (docs section 2.4); the cube's signed
// volume is +1.
constexpr std::array<std::uint16_t, 36> kOutward = {
    0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
    1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
};

// D3DCOLOR memory B,G,R,A: encodes to (-1, 2*128/255-1, 1).
constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};

constexpr std::uint32_t kTailWord = 0xdeadbeefu;
constexpr std::uint32_t kSentinel = 0x89abcdefu;

// 49-byte header: version 5, magic, lod 1, flags 3, unknown_11 1, bounds
// [-1,1]^3 and the material count.
void put_header(Bytes &out, std::uint32_t material_count) {
    put_u32(out, 5);
    out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    put_u32(out, 1); // lod
    put_u32(out, 3); // flags
    put_u32(out, 1); // unknown_11
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, -1.0f);
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, 1.0f);
    put_u32(out, material_count);
}

// Material name, four texture slots (first filled), the shipped twelve-1.0 /
// four-0.0 constants and opacity 1.0.
void put_material_prefix(Bytes &out, std::string_view name) {
    put_u32(out, name.size());
    out.insert(out.end(), name.begin(), name.end());
    const std::array<std::string_view, 4> slots = {std::string_view("a.dds"), std::string_view(),
                                                   std::string_view(), std::string_view()};
    for (std::string_view slot : slots) {
        put_u32(out, slot.size());
        out.insert(out.end(), slot.begin(), slot.end());
    }
    for (int i = 0; i < 12; ++i)
        put_f32(out, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(out, 0.0f);
    put_f32(out, 1.0f); // opacity
}

// GenericInterleaved24 cube block: pos@0, encoded normal@12, uv@16, tail,
// then the index block.
void put_cube_block(Bytes &out) {
    put_u32(out, 3); // primitive
    put_u32(out, 8);
    for (const auto &position : kCube) {
        put_f32(out, position[0]);
        put_f32(out, position[1]);
        put_f32(out, position[2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(out, 0.0f);
        put_f32(out, 0.0f);
    }
    put_u32(out, kTailWord);
    put_u32(out, 36);
    for (std::uint16_t index : kOutward)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

// EmissiveAlpha20 open sheet: flat quad, zero signed volume.
void put_open_sheet_block(Bytes &out) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    put_u32(out, 3);
    put_u32(out, 4);
    for (const auto &position : kQuad) {
        put_f32(out, position[0]);
        put_f32(out, position[1]);
        put_f32(out, position[2]);
        put_f32(out, 0.0f); // uv@12
        put_f32(out, 0.0f);
    }
    put_u32(out, kTailWord);
    put_u32(out, 6);
    for (std::uint16_t index : kIndices)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

Bytes make_rbm_cube() {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "Diffuse");
    put_cube_block(bytes);
    return bytes;
}

Bytes make_rbm_open_sheet() {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "EmissiveAlpha");
    put_open_sheet_block(bytes);
    return bytes;
}

// --- asset lookups ----------------------------------------------------------

std::optional<std::span<const std::uint8_t>> find_bytes(const std::map<std::string, Bytes> &assets,
                                                        std::string_view basename) {
    const auto it = assets.find(std::string(basename));
    if (it == assets.end())
        return std::nullopt;
    return std::span<const std::uint8_t>(it->second.data(), it->second.size());
}

JcWorldAssetLookup make_lookup(const std::map<std::string, Bytes> &lod_assets,
                               const std::map<std::string, Bytes> &rbm_assets) {
    JcWorldAssetLookup lookup;
    lookup.lod = [&lod_assets](std::string_view basename) {
        return find_bytes(lod_assets, basename);
    };
    lookup.rbm = [&rbm_assets](std::string_view basename) {
        return find_bytes(rbm_assets, basename);
    };
    return lookup;
}

} // namespace

TEST_CASE("world seam: the transform transpose maps stored columns to axis images") {
    // Row-major stored basis {1..9}: the Godot columns are the stored
    // matrix's columns (the images of the local axes).
    BloTransform transform;
    transform.basis = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    transform.translation = {10, 11, 12};
    const JcWorldTransform converted = jc_blo_transform_to_godot(transform);
    REQUIRE(converted.basis_columns[0] == 1.0f);
    REQUIRE(converted.basis_columns[1] == 4.0f);
    REQUIRE(converted.basis_columns[2] == 7.0f);
    REQUIRE(converted.basis_columns[3] == 2.0f);
    REQUIRE(converted.basis_columns[4] == 5.0f);
    REQUIRE(converted.basis_columns[5] == 8.0f);
    REQUIRE(converted.basis_columns[6] == 3.0f);
    REQUIRE(converted.basis_columns[7] == 6.0f);
    REQUIRE(converted.basis_columns[8] == 9.0f);
    REQUIRE(converted.translation[0] == 10.0f);
    REQUIRE(converted.translation[1] == 11.0f);
    REQUIRE(converted.translation[2] == 12.0f);
    // The standard determinant of the stored matrix (zero for {1..9}).
    REQUIRE(converted.determinant == 0.0);
}

TEST_CASE("world seam: rotation and mirrored determinants are preserved") {
    // 90-degree rotation about Y, stored row-major: rows (0,0,1),(0,1,0),(-1,0,0).
    BloTransform rotate;
    rotate.basis = {0, 0, 1, 0, 1, 0, -1, 0, 0};
    const JcWorldTransform rotated = jc_blo_transform_to_godot(rotate);
    REQUIRE(rotated.determinant == 1.0);
    // Column 0 is the image of local X: (0, 0, -1).
    REQUIRE(rotated.basis_columns[0] == 0.0f);
    REQUIRE(rotated.basis_columns[1] == 0.0f);
    REQUIRE(rotated.basis_columns[2] == -1.0f);
    REQUIRE(rotated.basis_columns[6] == 1.0f);
    REQUIRE(rotated.basis_columns[7] == 0.0f);
    REQUIRE(rotated.basis_columns[8] == 0.0f);

    // Mirrored basis: the negative determinant is preserved, never flipped.
    BloTransform mirror;
    mirror.basis = {-1, 0, 0, 0, 1, 0, 0, 0, 1};
    const JcWorldTransform mirrored = jc_blo_transform_to_godot(mirror);
    REQUIRE(mirrored.determinant == -1.0);
    REQUIRE(mirrored.basis_columns[0] == -1.0f);
    REQUIRE(mirrored.basis_columns[4] == 1.0f);
    REQUIRE(mirrored.basis_columns[8] == 1.0f);
}

TEST_CASE("world seam: a placeable record places its first level with references") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\crate_a.lod");
    put_inst_terminator(property);
    put_top_level(file, 0x11110001u, 0x000cu, identity_basis(), {10.0f, 20.0f, 30.0f}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> lod_assets{
        {"crate_a.lod", lod_text({"models\\crate_a.rbm"})}};
    const std::map<std::string, Bytes> rbm_assets{{"crate_a.rbm", cube}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));

    REQUIRE(plan.placements.size() == 1);
    REQUIRE(plan.placed_count == 1);
    REQUIRE(plan.skipped_count == 0);
    REQUIRE(plan.nested_reported_count == 0);
    const JcWorldPlacement &placement = plan.placements[0];
    REQUIRE(placement.placed);
    REQUIRE(placement.disposition == "placed");
    REQUIRE(placement.reason.empty());
    REQUIRE(placement.instance_id == 0x11110001u);
    REQUIRE(placement.lod_reference == "models\\crate_a.lod");
    REQUIRE(placement.rbm_reference == "models\\crate_a.rbm");
    REQUIRE(placement.lod_level_index == 0);
    REQUIRE(placement.surface_count == 1);
    REQUIRE(placement.additional_references.empty());
    REQUIRE(placement.transform.determinant == 1.0);
    REQUIRE(placement.transform.translation[0] == 10.0f);
    REQUIRE(placement.transform.translation[1] == 20.0f);
    REQUIRE(placement.transform.translation[2] == 30.0f);
    // Identity basis: every column is the matching unit axis.
    REQUIRE(placement.transform.basis_columns[0] == 1.0f);
    REQUIRE(placement.transform.basis_columns[4] == 1.0f);
    REQUIRE(placement.transform.basis_columns[8] == 1.0f);
}

TEST_CASE("world seam: the first placeable level wins across placeholders and missing meshes") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\prop.lod");
    put_inst_terminator(property);
    put_top_level(file, 7, 0, identity_basis(), {1, 2, 3}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    // Level 0 is a placeholder, level 1 names a mesh that is not supplied,
    // level 2 is the placeable cube.
    const std::map<std::string, Bytes> lod_assets{{
        "prop.lod",
        lod_text({"-", "models\\missing.rbm", "models\\good.rbm"}),
    }};
    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> rbm_assets{{"good.rbm", cube}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));

    REQUIRE(plan.placed_count == 1);
    const JcWorldPlacement &placement = plan.placements[0];
    REQUIRE(placement.placed);
    REQUIRE(placement.rbm_reference == "models\\good.rbm");
    REQUIRE(placement.lod_level_index == 2);
    REQUIRE(placement.surface_count == 1);
}

TEST_CASE("world seam: the first placeable lod reference wins and the rest are reported") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\gone.lod");
    put_string_form1(property, "models\\good.lod");
    put_inst_terminator(property);
    put_top_level(file, 9, 0, identity_basis(), {0, 0, 0}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const std::map<std::string, Bytes> lod_assets{{"good.lod", lod_text({"models\\good.rbm"})}};
    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> rbm_assets{{"good.rbm", cube}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));

    REQUIRE(plan.placed_count == 1);
    const JcWorldPlacement &placement = plan.placements[0];
    REQUIRE(placement.placed);
    REQUIRE(placement.lod_reference == "models\\good.lod");
    // The unresolvable reference is reported, not placed.
    REQUIRE(placement.additional_references.size() == 1);
    REQUIRE(placement.additional_references[0] == "models\\gone.lod");
}

TEST_CASE("world seam: nested records are reported with their transform, never composed") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\crate_a.lod");
    put_inst_terminator(property);
    put_top_level(file, 1, 0, identity_basis(), {1, 0, 0}, property);
    const std::array<std::uint8_t, 5> common = {0x01, 0x01, 0x00, 0x00, 0x00};
    put_nested(file, 0x0021, 0x05d434b9u, common, identity_basis(), {5, 5, 5}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);
    REQUIRE(parsed.value().records.size() == 2);

    const std::map<std::string, Bytes> lod_assets{
        {"crate_a.lod", lod_text({"models\\crate_a.rbm"})}};
    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> rbm_assets{{"crate_a.rbm", cube}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));

    REQUIRE(plan.placements.size() == 2);
    REQUIRE(plan.placed_count == 1);
    REQUIRE(plan.nested_reported_count == 1);
    // The parent places independently; the nested record is only reported.
    REQUIRE(plan.placements[0].placed);
    REQUIRE(plan.placements[1].kind == BloRecordKind::Nested);
    REQUIRE_FALSE(plan.placements[1].placed);
    REQUIRE(plan.placements[1].disposition == "nested_reported");
    REQUIRE(plan.placements[1].reason.find("not decoded") != std::string::npos);
    // The nested transform is reported as-is (no parent composition).
    REQUIRE(plan.placements[1].transform.translation[0] == 5.0f);
    REQUIRE(plan.placements[1].lod_reference.empty());
}

TEST_CASE("world seam: unclassified markers stay excluded and are reported") {
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, {});
    // A transform marker with no recognised header before it.
    for (int i = 0; i < 16; ++i)
        put_u8(file, static_cast<std::uint8_t>(0xa0 + i));
    put_marker(file);
    for (int i = 0; i < 12; ++i)
        put_f32(file, i == 0 || i == 4 || i == 8 ? 1.0f : 0.0f);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);
    REQUIRE(parsed.value().records.size() == 1);
    REQUIRE(parsed.value().unclassified_count == 1);

    const std::map<std::string, Bytes> lod_assets;
    const std::map<std::string, Bytes> rbm_assets;
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));
    REQUIRE(plan.unclassified_count == 1);
    REQUIRE(plan.placements.size() == 1); // the marker is not a placement
    REQUIRE(plan.placed_count == 0);
    REQUIRE(plan.skipped_count == 1); // the bare record has no .lod reference
}

TEST_CASE("world seam: missing, unparseable and empty lods skip with reason trails") {
    // Record 1 references a lod that is not supplied; record 2 references a
    // lod whose only rbm is garbage; record 3 references an empty lod.
    Bytes file;
    Bytes property1;
    put_string_form1(property1, "models\\gone.lod");
    put_inst_terminator(property1);
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property1);
    Bytes property2;
    put_string_form1(property2, "models\\broken.lod");
    put_inst_terminator(property2);
    put_top_level(file, 2, 0, identity_basis(), {0, 0, 0}, property2);
    Bytes property3;
    put_string_form1(property3, "models\\empty.lod");
    put_inst_terminator(property3);
    put_top_level(file, 3, 0, identity_basis(), {0, 0, 0}, property3);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const Bytes garbage = {0x00, 0x11, 0x22, 0x33};
    const std::map<std::string, Bytes> lod_assets{{
                                                      "broken.lod",
                                                      lod_text({"models\\broken.rbm"}),
                                                  },
                                                  {"empty.lod", lod_text({})}};
    const std::map<std::string, Bytes> rbm_assets{{"broken.rbm", garbage}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));

    REQUIRE(plan.placed_count == 0);
    REQUIRE(plan.skipped_count == 3);
    REQUIRE(plan.placements[0].reason.find("'models\\gone.lod' not found") != std::string::npos);
    REQUIRE(plan.placements[1].reason.find("unparseable") != std::string::npos);
    REQUIRE(plan.placements[2].reason.find("lists no levels") != std::string::npos);
    for (const JcWorldPlacement &placement : plan.placements) {
        REQUIRE_FALSE(placement.placed);
        REQUIRE(placement.disposition == "skipped");
    }
}

TEST_CASE("world seam: a record without a lod reference skips") {
    Bytes file;
    Bytes property;
    put_inst_terminator(property);
    put_top_level(file, 4, 0, identity_basis(), {0, 0, 0}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const std::map<std::string, Bytes> lod_assets;
    const std::map<std::string, Bytes> rbm_assets;
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));
    REQUIRE(plan.skipped_count == 1);
    REQUIRE(plan.placements[0].disposition == "skipped");
    REQUIRE(plan.placements[0].reason == "no .lod reference");
}

TEST_CASE("world seam: an open-sheet-only mesh builds nothing and skips") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\sheet.lod");
    put_inst_terminator(property);
    put_top_level(file, 5, 0, identity_basis(), {0, 0, 0}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const std::map<std::string, Bytes> lod_assets{{"sheet.lod", lod_text({"models\\sheet.rbm"})}};
    const std::map<std::string, Bytes> rbm_assets{{"sheet.rbm", make_rbm_open_sheet()}};
    const JcWorldScenePlan plan =
        jc_plan_world_scene(parsed.value(), make_lookup(lod_assets, rbm_assets));
    REQUIRE(plan.placed_count == 0);
    REQUIRE(plan.placements[0].reason.find("builds no surfaces") != std::string::npos);
}

TEST_CASE("world seam: the scene hash is deterministic and input-sensitive") {
    Bytes file;
    Bytes property;
    put_string_form1(property, "models\\crate_a.lod");
    put_inst_terminator(property);
    put_top_level(file, 0x11110001u, 0x000cu, identity_basis(), {10.0f, 20.0f, 30.0f}, property);
    auto parsed = jc_parse_blo(file, "synthetic");
    REQUIRE(parsed);

    const std::map<std::string, Bytes> lod_assets{
        {"crate_a.lod", lod_text({"models\\crate_a.rbm"})}};
    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> rbm_assets{{"crate_a.rbm", cube}};
    const JcWorldAssetLookup lookup = make_lookup(lod_assets, rbm_assets);

    const JcWorldScenePlan first = jc_plan_world_scene(parsed.value(), lookup);
    const JcWorldScenePlan second = jc_plan_world_scene(parsed.value(), lookup);
    REQUIRE(first.scene_hash == second.scene_hash);
    REQUIRE(first.scene_hash != 0);
    // Identical inputs also produce identical placement content.
    REQUIRE(first.placed_count == second.placed_count);
    REQUIRE(first.placements[0].lod_reference == second.placements[0].lod_reference);
    REQUIRE(first.placements[0].transform.determinant ==
            second.placements[0].transform.determinant);
    for (std::size_t i = 0; i < 9; ++i) {
        REQUIRE(first.placements[0].transform.basis_columns[i] ==
                second.placements[0].transform.basis_columns[i]);
    }

    // One changed translation byte changes the hash.
    Bytes changed = file;
    const JCOffset marker_offset = parsed.value().records[0].marker_offset;
    // Translation starts at marker + 5 + 36 = marker + 41; tweak its first byte.
    changed[static_cast<std::size_t>(marker_offset) + 41] ^= 0x01u;
    auto reparsed = jc_parse_blo(changed, "synthetic");
    REQUIRE(reparsed);
    const JcWorldScenePlan third = jc_plan_world_scene(reparsed.value(), lookup);
    REQUIRE(third.scene_hash != first.scene_hash);
}

TEST_CASE("world seam: frame camera parameters match docs section 5.11") {
    const JcFrameCameraParams params = jc_frame_camera_params();
    REQUIRE(params.frame == 4230u);
    REQUIRE(params.eye[0] == 14803.628);
    REQUIRE(params.eye[1] == 123.680);
    REQUIRE(params.eye[2] == -13790.794);
    REQUIRE(params.target[0] == 14607.6937);
    REQUIRE(params.target[1] == -103.3252);
    REQUIRE(params.target[2] == -13799.6454);
    REQUIRE(params.fov_degrees == 65.0);
    REQUIRE(params.forward[0] == -0.6531);
    REQUIRE(params.forward[1] == -0.7567);
    REQUIRE(params.forward[2] == -0.0295);
    REQUIRE(params.pitch_degrees == -49.17);
    REQUIRE(params.roll_degrees == -0.71);
    REQUIRE(params.clip_depth == "vulkan_right_handed_0_1");
    REQUIRE(params.y_flip);
    // The documented forward is normalize(target - eye) to rounding.
    const std::array<double, 3> delta = {params.target[0] - params.eye[0],
                                         params.target[1] - params.eye[1],
                                         params.target[2] - params.eye[2]};
    const double length =
        std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    REQUIRE(std::abs(delta[0] / length - params.forward[0]) < 1e-4);
    REQUIRE(std::abs(delta[1] / length - params.forward[1]) < 1e-4);
    REQUIRE(std::abs(delta[2] / length - params.forward[2]) < 1e-4);
}
