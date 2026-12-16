// Mesh bridge planning-seam tests (M3/PR4): winding normalization, skip
// dispositions and surface counts, exercised without a running Godot. The
// fixtures are synthetic bytes only (CI-safe, no original assets); layouts
// follow docs/decoding-reference.md sections 2.1/2.2/2.4 and mirror the
// fixture builders in test_rbm_model_reader.cpp. The Godot-facing half of
// the bridge (ArrayMesh, materials, descriptors) is covered by the
// extension smoke test.
//
// mesh_bridge.cpp also contains the Godot-facing JCMeshBridge class; these
// tests link godot-cpp but only call the pure planning functions. Any Godot
// Variant call without a running engine would crash, so none is made here.

#include "assets/rbm_model_reader.hpp"
#include "extension/mesh_bridge.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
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

void put_str(Bytes &out, std::string_view text) {
    put_u32(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
}

// --- shared fixture constants ------------------------------------------------

// Unit-quad positions (flat z=0 sheet) and the closed unit cube.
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

// Outward CCW in right-handed space (docs/decoding-reference.md 2.4); the
// signed volume of this cube is +1.
constexpr std::array<std::uint16_t, 36> kOutward = {
    0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
    1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
};

// D3DCOLOR memory B,G,R,A: encodes to (-1, 2*128/255-1, 1).
constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};

constexpr std::uint32_t kTailWord = 0xdeadbeefu;
constexpr std::uint32_t kSentinel = 0x89abcdefu;

// --- fixture builders ----------------------------------------------------------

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
    put_str(out, name);
    put_str(out, "a.dds");
    put_str(out, "");
    put_str(out, "");
    put_str(out, "");
    for (int i = 0; i < 12; ++i)
        put_f32(out, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(out, 0.0f);
    put_f32(out, 1.0f); // opacity
}

// GenericInterleaved24 cube block: pos@0, encoded normal@12, uv@16, tail,
// then the index block. `reversed` swaps each triangle's winding.
void put_cube_block(Bytes &out, bool reversed) {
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
    for (std::size_t i = 0; i < kOutward.size(); i += 3) {
        if (reversed) {
            put_u16(out, kOutward[i]);
            put_u16(out, kOutward[i + 2]);
            put_u16(out, kOutward[i + 1]);
        } else {
            put_u16(out, kOutward[i]);
            put_u16(out, kOutward[i + 1]);
            put_u16(out, kOutward[i + 2]);
        }
    }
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
    for (const std::uint16_t index : kIndices)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

// Skinned bind-pose block: SoA positions, 28-byte attribute records and the
// bone stream (repeated count, 4 x 8-byte records, 21-word palette with the
// single global bone 11). Weighted slot 2 carries weight 255 of 255.
void put_skinned_block(Bytes &out) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    put_u32(out, 3);
    put_u32(out, 4);
    for (const auto &position : kQuad) {
        put_f32(out, position[0]);
        put_f32(out, position[1]);
        put_f32(out, position[2]);
    }
    put_u32(out, 4); // repeated count
    for (std::size_t i = 0; i < 4; ++i) {
        out.insert(out.end(), {255, 127, 127, 128}); // encoded normal (alpha 128)
        out.insert(out.end(), {127, 127, 255, 128}); // tangent
        out.insert(out.end(), {127, 255, 127, 128}); // bitangent
        put_f32(out, static_cast<float>(i) * 0.25f); // uv0@12
        put_f32(out, 0.5f);
        put_f32(out, static_cast<float>(i) * 0.25f); // uv1@20
        put_f32(out, 0.5f);
    }
    put_u32(out, 4); // bone stream repeated count
    for (std::size_t i = 0; i < 4; ++i) {
        put_u8(out, 0);
        put_u8(out, 0);
        put_u8(out, 255);
        put_u8(out, 0); // weights: slot 2 carries everything
        for (std::size_t slot = 0; slot < 4; ++slot)
            put_u8(out, 0); // palette indices
    }
    put_u32(out, 1); // palette flag
    put_u32(out, 4); // palette count
    put_u32(out, 0);
    put_u32(out, 11); // palette entry 0: global bone 11
    for (int entry = 1; entry < 18; ++entry)
        put_u32(out, 0xffffffffu);
    put_u32(out, 6);
    for (const std::uint16_t index : kIndices)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

Bytes make_rbm_cube(bool reversed = false) {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "Diffuse");
    put_cube_block(bytes, reversed);
    return bytes;
}

Bytes make_rbm_open_sheet() {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "EmissiveAlpha");
    put_open_sheet_block(bytes);
    return bytes;
}

Bytes make_rbm_skinned() {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "ShirtSkinnedBump");
    put_skinned_block(bytes);
    return bytes;
}

// Two-material file: outward cube (Generic24) then open sheet (EmissiveAlpha).
Bytes make_rbm_mixed() {
    Bytes bytes;
    put_header(bytes, 2);
    put_material_prefix(bytes, "Diffuse");
    put_cube_block(bytes, false);
    put_material_prefix(bytes, "EmissiveAlpha");
    put_open_sheet_block(bytes);
    return bytes;
}

} // namespace

TEST_CASE("mesh plan: outward-wound closed cube is preserved") {
    auto parsed = jc_parse_rbm(make_rbm_cube(false), "fixture");
    REQUIRE(parsed.has_value());
    const RbmModel &model = parsed.value();
    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);

    REQUIRE(plan.surfaces.size() == 1);
    REQUIRE(plan.built_count == 1);
    REQUIRE(plan.skipped_count == 0);

    const RbmSurfacePlan &surface = plan.surfaces[0];
    REQUIRE(surface.material_index == 0);
    REQUIRE(surface.material_name == "Diffuse");
    REQUIRE_FALSE(surface.skipped);
    REQUIRE_FALSE(surface.skinned);
    REQUIRE(surface.winding == RbmSurfaceWinding::Preserved);
    REQUIRE(surface.signed_volume > 0.0);
    REQUIRE(surface.vertex_count == 8);
    REQUIRE(surface.source_index_count == 36);
    REQUIRE(surface.index_count == 36);
    REQUIRE(surface.skip_reason.empty());

    // Preserved winding keeps the stored indices verbatim.
    REQUIRE(jc_rbm_surface_indices(model.materials[0], surface) == model.materials[0].indices);
}

TEST_CASE("mesh plan: inward-wound closed mesh normalizes per triangle") {
    auto outward = jc_parse_rbm(make_rbm_cube(false), "fixture");
    auto inward = jc_parse_rbm(make_rbm_cube(true), "fixture");
    REQUIRE(outward.has_value());
    REQUIRE(inward.has_value());

    const RbmModel &model = inward.value();
    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);
    REQUIRE(plan.built_count == 1);
    REQUIRE(plan.skipped_count == 0);

    const RbmSurfacePlan &surface = plan.surfaces[0];
    REQUIRE(surface.winding == RbmSurfaceWinding::Reversed);
    REQUIRE(surface.signed_volume < 0.0);
    REQUIRE(surface.index_count == 36);

    const std::vector<std::uint16_t> &source = model.materials[0].indices;
    const std::vector<std::uint16_t> wound = jc_rbm_surface_indices(model.materials[0], surface);
    REQUIRE(wound.size() == source.size());
    // Each triangle's last two indices are swapped; never a global flip.
    for (std::size_t tri = 0; tri < source.size(); tri += 3) {
        REQUIRE(wound[tri] == source[tri]);
        REQUIRE(wound[tri + 1] == source[tri + 2]);
        REQUIRE(wound[tri + 2] == source[tri + 1]);
    }
    // Normalizing the inward cube restores exactly the outward winding.
    REQUIRE(wound == outward.value().materials[0].indices);
}

TEST_CASE("mesh plan: open sheet is skipped with a reason") {
    auto parsed = jc_parse_rbm(make_rbm_open_sheet(), "fixture");
    REQUIRE(parsed.has_value());
    const RbmModel &model = parsed.value();
    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);

    REQUIRE(plan.built_count == 0);
    REQUIRE(plan.skipped_count == 1);

    const RbmSurfacePlan &surface = plan.surfaces[0];
    REQUIRE(surface.skipped);
    REQUIRE(surface.winding == RbmSurfaceWinding::Skipped);
    REQUIRE_FALSE(surface.skip_reason.empty());
    REQUIRE(surface.index_count == 0);
    REQUIRE(surface.source_index_count == 6);
    REQUIRE(surface.vertex_count == 4);
    REQUIRE(std::abs(surface.signed_volume) <= 1e-6);

    REQUIRE(jc_rbm_surface_indices(model.materials[0], surface).empty());
}

TEST_CASE("mesh plan: skinned bind pose passes through untouched") {
    RbmParseOptions options;
    options.allow_skinned_bind_pose = true;
    auto parsed = jc_parse_rbm(make_rbm_skinned(), "fixture", options);
    REQUIRE(parsed.has_value());
    const RbmModel &model = parsed.value();
    REQUIRE(model.skinned);

    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);
    REQUIRE(plan.built_count == 1);
    REQUIRE(plan.skipped_count == 0);

    const RbmSurfacePlan &surface = plan.surfaces[0];
    REQUIRE(surface.skinned);
    REQUIRE_FALSE(surface.skipped);
    // The fixture quad is flat (zero volume), but skinned materials never
    // skip or reverse: the opposite convention is a world-loader concern.
    REQUIRE(std::abs(surface.signed_volume) <= 1e-6);
    REQUIRE(surface.winding == RbmSurfaceWinding::Preserved);
    REQUIRE(surface.index_count == 6);
    REQUIRE(jc_rbm_surface_indices(model.materials[0], surface) == model.materials[0].indices);
}

TEST_CASE("mesh plan: mixed model counts built and skipped surfaces") {
    auto parsed = jc_parse_rbm(make_rbm_mixed(), "fixture");
    REQUIRE(parsed.has_value());
    const RbmModel &model = parsed.value();
    REQUIRE(model.materials.size() == 2);

    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);
    REQUIRE(plan.surfaces.size() == 2); // parallel to model.materials
    REQUIRE(plan.built_count == 1);
    REQUIRE(plan.skipped_count == 1);

    REQUIRE(plan.surfaces[0].material_index == 0);
    REQUIRE(plan.surfaces[0].material_name == "Diffuse");
    REQUIRE_FALSE(plan.surfaces[0].skipped);
    REQUIRE(plan.surfaces[0].winding == RbmSurfaceWinding::Preserved);

    REQUIRE(plan.surfaces[1].material_index == 1);
    REQUIRE(plan.surfaces[1].material_name == "EmissiveAlpha");
    REQUIRE(plan.surfaces[1].skipped);
    REQUIRE(plan.surfaces[1].winding == RbmSurfaceWinding::Skipped);
}

TEST_CASE("mesh plan: empty model plans no surfaces") {
    const RbmMeshPlan plan = jc_rbm_plan_mesh(RbmModel{});
    REQUIRE(plan.surfaces.empty());
    REQUIRE(plan.built_count == 0);
    REQUIRE(plan.skipped_count == 0);
}

TEST_CASE("mesh bridge: winding names are stable") {
    REQUIRE(std::string_view(jc_rbm_surface_winding_name(RbmSurfaceWinding::Preserved)) ==
            "preserved");
    REQUIRE(std::string_view(jc_rbm_surface_winding_name(RbmSurfaceWinding::Reversed)) ==
            "reversed");
    REQUIRE(std::string_view(jc_rbm_surface_winding_name(RbmSurfaceWinding::Skipped)) == "skipped");
}
