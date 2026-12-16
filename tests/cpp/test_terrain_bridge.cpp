// Terrain bridge planning-seam tests (M4): the shared drawn/collision
// triangle plan, scale-model heights, world frame, normals and chunk-relative
// UVs, exercised without a running Godot. The fixtures are synthetic bytes
// only (CI-safe, no original assets); layouts follow
// docs/decoding-reference.md section 5.1 and mirror the fixture builders in
// test_terrain_reader.cpp. The Godot-facing half of the bridge (ArrayMesh,
// placeholder material, dictionaries) is covered by the extension smoke test.
//
// terrain_bridge.cpp also contains the Godot-facing JCTerrainBridge class;
// these tests link godot-cpp but only call the pure planning functions. Any
// Godot Variant call without a running engine would crash, so none is made
// here.

#include "assets/terrain_reader.hpp"
#include "extension/terrain_bridge.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u16(Bytes &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

// The 512x512 u16 grid as little-endian bytes, row-major samples[z*512+x].
void put_grid(Bytes &out, const std::vector<std::uint16_t> &samples) {
    for (const std::uint16_t sample : samples)
        put_u16(out, sample);
}

// Synthetic sample pattern with slopes in both axes: (x*3 + z*5) & 0xffff.
std::uint16_t pattern_sample(std::uint32_t x, std::uint32_t z) {
    return static_cast<std::uint16_t>((x * 3u + z * 5u) & 0xffffu);
}

std::vector<std::uint16_t> pattern_samples() {
    std::vector<std::uint16_t> samples;
    samples.reserve(kTerrainGridSampleCount);
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z)
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x)
            samples.push_back(pattern_sample(x, z));
    return samples;
}

// Parses synthetic bytes into a heightfield; every test starts here.
TerrainHeightfield parse_pattern_field() {
    Bytes bytes;
    bytes.reserve(kTerrainGridBytes);
    put_grid(bytes, pattern_samples());
    auto parsed = jc_parse_global_heights(bytes, "fixture");
    REQUIRE(parsed.has_value());
    return std::move(parsed.value());
}

// A field with a constant sample value (flat terrain).
TerrainHeightfield parse_flat_field(std::uint16_t value) {
    std::vector<std::uint16_t> samples(kTerrainGridSampleCount, value);
    Bytes bytes;
    bytes.reserve(kTerrainGridBytes);
    put_grid(bytes, samples);
    auto parsed = jc_parse_global_heights(bytes, "fixture");
    REQUIRE(parsed.has_value());
    return std::move(parsed.value());
}

// The documented kDrawnU16 height of one sample, evaluated independently of
// the reader (docs section 5.1: sample * 1785/65535).
float drawn_height(std::uint16_t sample) {
    return static_cast<float>(sample) * (1785.0f / 65535.0f);
}

} // namespace

TEST_CASE("terrain plan: counts match the patch grid") {
    const TerrainHeightfield field = parse_pattern_field();

    SECTION("small patch: 4x4 samples is 3x3 cells") {
        auto planned = jc_terrain_plan_patch(field, 0, 0, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        REQUIRE(plan.positions.size() == 16);
        REQUIRE(plan.normals.size() == 16);
        REQUIRE(plan.uvs.size() == 16);
        REQUIRE(plan.vertex_count == 16);
        REQUIRE(plan.triangle_count == 18); // 3*3 cells * 2
        REQUIRE(plan.index_count == 54);    // 18 * 3
    }

    SECTION("rectangular patch: 9x5 samples is 8x4 cells") {
        auto planned = jc_terrain_plan_patch(field, 256, 128, 9, 5, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        REQUIRE(plan.vertex_count == 45);
        REQUIRE(plan.triangle_count == 64); // 8*4*2
        REQUIRE(plan.index_count == 192);
    }

    SECTION("full grid matches the documented index bound") {
        auto planned = jc_terrain_plan_patch(field, 0, 0, kTerrainGridWidth, kTerrainGridHeight,
                                             TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        REQUIRE(plan.vertex_count == 262144);
        REQUIRE(plan.triangle_count == 522242); // 511*511*2
        REQUIRE(plan.index_count == 1566726);   // docs section 5.1 bound
    }
}

TEST_CASE("terrain plan: indices are jc_terrain_patch_indices verbatim on the b-c diagonal") {
    const TerrainHeightfield field = parse_pattern_field();
    constexpr std::uint32_t width = 6;
    constexpr std::uint32_t height = 5;
    auto planned = jc_terrain_plan_patch(field, 3, 7, width, height, TerrainSourceSlot::Drawn);
    REQUIRE(planned.has_value());
    const TerrainPatchPlan &plan = planned.value();

    // The plan carries exactly the reader's index list: drawn and collision
    // (M8) consume one identical triangle sequence (plan section 5.3).
    auto expected = jc_terrain_patch_indices(3, 7, width, height);
    REQUIRE(expected.has_value());
    REQUIRE(plan.indices == expected.value());

    // Per-cell diagonal for a few cells: the pair (a,b,c)+(b,d,c) shares the
    // b-c edge (kTerrainPatchDiagonal), in cell order z outer, x inner.
    REQUIRE(kTerrainPatchDiagonal == "bc");
    const std::pair<std::uint32_t, std::uint32_t> cells[] = {
        {0, 0}, {2, 1}, {width - 2, height - 2}};
    for (const auto &[cx, cz] : cells) {
        const std::uint32_t a = cz * width + cx;
        const std::uint32_t b = a + 1;
        const std::uint32_t c = a + width;
        const std::uint32_t d = c + 1;
        const std::size_t offset = static_cast<std::size_t>(cz * (width - 1) + cx) * 6;
        REQUIRE(plan.indices.size() > offset + 5);
        const std::uint32_t tri1[] = {plan.indices[offset], plan.indices[offset + 1],
                                      plan.indices[offset + 2]};
        const std::uint32_t tri2[] = {plan.indices[offset + 3], plan.indices[offset + 4],
                                      plan.indices[offset + 5]};
        // Triangle 1 is a-b-c, triangle 2 is b-d-c; both contain b and c, so
        // b-c is the shared diagonal of the cell.
        REQUIRE(tri1[0] == a);
        REQUIRE(tri1[1] == b);
        REQUIRE(tri1[2] == c);
        REQUIRE(tri2[0] == b);
        REQUIRE(tri2[1] == d);
        REQUIRE(tri2[2] == c);
    }

    // The containment rule that names the split: a-b-c when fx+fz <= 1, else
    // b-d-c (docs section 5.1).
    REQUIRE(jc_terrain_cell_triangle(0.25f, 0.25f) == TerrainCellTriangle::Abc);
    REQUIRE(jc_terrain_cell_triangle(0.5f, 0.5f) == TerrainCellTriangle::Abc); // sum == 1
    REQUIRE(jc_terrain_cell_triangle(0.9f, 0.9f) == TerrainCellTriangle::Bdc);
}

TEST_CASE("terrain plan: drawn-scale heights pin kDrawnU16") {
    SECTION("sample 0 is exactly zero and the formula pins other samples") {
        const TerrainHeightfield field = parse_pattern_field();
        auto planned = jc_terrain_plan_patch(field, 0, 0, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        // Vertex (x,z) carries sample (x*3 + z*5); vertex 0 is sample 0.
        REQUIRE(plan.positions[0][1] == 0.0f);
        REQUIRE(plan.positions[1][1] == Approx(drawn_height(pattern_sample(1, 0))));
        REQUIRE(plan.positions[4][1] == Approx(drawn_height(pattern_sample(0, 1))));
        REQUIRE(plan.positions[5][1] == Approx(drawn_height(pattern_sample(1, 1))));
        // The maximum sample lands on the documented maximum height.
        REQUIRE(drawn_height(65535) == Approx(1785.0f).margin(0.01f));
    }

    SECTION("the slot's model is honoured, constants never merged") {
        // Sample 256 distinguishes the models: drawn 256*1785/65535 ~= 6.9728,
        // rework 256/256*7 = 7.0 exactly, guest byte (256>>8)*7.0000005.
        const std::size_t drawn_slot = static_cast<std::size_t>(TerrainSourceSlot::Drawn);

        TerrainHeightfield rework_field = parse_pattern_field();
        rework_field.sources.slots[drawn_slot] = TerrainHeightModel::kReworkU16;
        auto rework = jc_terrain_plan_patch(rework_field, 4, 4, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE(rework.has_value());
        // Sample at (4,4) = 4*3+4*5 = 32; rework height = 32/256*7 = 0.875.
        REQUIRE(rework.value().positions[0][1] == Approx(32.0f / 256.0f * 7.0f));
        REQUIRE(rework.value().scale_provenance == JCProvenance::native);

        // Sample 300 >> 8 = 1; the guest height is 1 * 7.0000005 (the guest
        // getter's documented byte scale, docs section 5.1).
        TerrainHeightfield guest_field = parse_flat_field(300);
        guest_field.sources.slots[drawn_slot] = TerrainHeightModel::kGuestByte;
        auto guest = jc_terrain_plan_patch(guest_field, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE(guest.has_value());
        REQUIRE(guest.value().positions[0][1] == Approx(7.0000005f).margin(1e-5f));
        REQUIRE(guest.value().scale_provenance == JCProvenance::native);

        // The drawn model stays separate from rework: sample 256 under the
        // drawn scale differs from the rework 7.0 by more than the model gap
        // (docs section 5.1: do not merge constants).
        const TerrainHeightfield drawn_flat = parse_flat_field(256);
        auto drawn = jc_terrain_plan_patch(drawn_flat, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE(drawn.has_value());
        REQUIRE(drawn.value().positions[0][1] == Approx(drawn_height(256)));
        REQUIRE(std::abs(drawn.value().positions[0][1] - 7.0f) > 0.02f);
        REQUIRE(drawn.value().scale_provenance == JCProvenance::decoded);
    }

    SECTION("sample 256 under rework is exactly 7.0 (power-of-two exactness)") {
        TerrainHeightfield field = parse_flat_field(256);
        const std::size_t drawn_slot = static_cast<std::size_t>(TerrainSourceSlot::Drawn);
        field.sources.slots[drawn_slot] = TerrainHeightModel::kReworkU16;
        auto planned = jc_terrain_plan_patch(field, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        REQUIRE(planned.value().positions[0][1] == 7.0f);
    }
}

TEST_CASE("terrain plan: world frame is Y-up metres from the field origin") {
    const TerrainHeightfield field = parse_pattern_field();
    // Patch at sample (256,128): world (-16384 + 256*64, ., -16384 + 128*64)
    // = (0, ., -8192) exactly (64 m cells are powers of two).
    auto planned = jc_terrain_plan_patch(field, 256, 128, 2, 2, TerrainSourceSlot::Drawn);
    REQUIRE(planned.has_value());
    const TerrainPatchPlan &plan = planned.value();
    REQUIRE(plan.origin_world_x == 0.0f);
    REQUIRE(plan.origin_world_z == -8192.0f);
    REQUIRE(plan.cell_size == 64.0f);
    // Vertex (0,0) sits at the patch world corner, Y = the scaled sample.
    const std::uint16_t corner = field.samples[128 * kTerrainGridWidth + 256];
    REQUIRE(plan.positions[0][0] == 0.0f);
    REQUIRE(plan.positions[0][1] == Approx(drawn_height(corner)));
    REQUIRE(plan.positions[0][2] == -8192.0f);
    // +x and +z steps are one cell each; no axis conversion, Y-up.
    REQUIRE(plan.positions[1][0] == 64.0f);
    REQUIRE(plan.positions[1][2] == -8192.0f);
    REQUIRE(plan.positions[2][0] == 0.0f);
    REQUIRE(plan.positions[2][2] == -8128.0f);
}

TEST_CASE("terrain plan: normals are upward and unit-ish") {
    SECTION("sloped patch: every normal is upward and unit length") {
        // The pattern is gently sloped (a few metres across 64 m cells), so
        // the normals are near-vertical but must still be unit length.
        const TerrainHeightfield field = parse_pattern_field();
        auto planned = jc_terrain_plan_patch(field, 0, 0, 9, 9, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        for (const std::array<float, 3> &normal : plan.normals) {
            const double length = std::sqrt(static_cast<double>(normal[0]) * normal[0] +
                                            static_cast<double>(normal[1]) * normal[1] +
                                            static_cast<double>(normal[2]) * normal[2]);
            REQUIRE(length == Approx(1.0).margin(1e-4));
            REQUIRE(normal[1] > 0.0f); // upward, never the decoded downward face
        }
    }

    SECTION("steep patch: normals tilt with the slope but stay upward") {
        // Sample x*4000 rises ~109 m per 64 m cell inside the patch (no u16
        // wrap for x <= 8): the face normals must tilt well away from up.
        std::vector<std::uint16_t> samples;
        samples.reserve(kTerrainGridSampleCount);
        for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z)
            for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x)
                samples.push_back(static_cast<std::uint16_t>((x * 4000u) & 0xffffu));
        Bytes bytes;
        bytes.reserve(kTerrainGridBytes);
        put_grid(bytes, samples);
        auto parsed = jc_parse_global_heights(bytes, "fixture");
        REQUIRE(parsed.has_value());
        auto planned = jc_terrain_plan_patch(parsed.value(), 0, 0, 9, 9, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        bool saw_tilt = false;
        for (const std::array<float, 3> &normal : plan.normals) {
            const double length = std::sqrt(static_cast<double>(normal[0]) * normal[0] +
                                            static_cast<double>(normal[1]) * normal[1] +
                                            static_cast<double>(normal[2]) * normal[2]);
            REQUIRE(length == Approx(1.0).margin(1e-4));
            REQUIRE(normal[1] > 0.0f);
            if (normal[1] < 0.9f)
                saw_tilt = true;
        }
        REQUIRE(saw_tilt);
    }

    SECTION("flat patch: every normal is exactly up") {
        const TerrainHeightfield field = parse_flat_field(12345);
        auto planned = jc_terrain_plan_patch(field, 0, 0, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        for (const std::array<float, 3> &normal : planned.value().normals) {
            REQUIRE(normal[0] == 0.0f);
            REQUIRE(normal[1] == 1.0f);
            REQUIRE(normal[2] == 0.0f);
        }
        // Flat heights still follow the scale model.
        REQUIRE(planned.value().positions[0][1] == Approx(drawn_height(12345)));
    }
}

TEST_CASE("terrain plan: UVs are chunk-relative on the 512 m grid") {
    SECTION("interior patch: UV is local offset / 512") {
        // Sample origin (9,9) is world (-15808,-15808), inside one chunk:
        // u_base = 576/512 = 1.125 -> u starts at 0.125.
        const TerrainHeightfield field = parse_pattern_field();
        auto planned = jc_terrain_plan_patch(field, 9, 9, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        const float expected[] = {0.125f, 0.25f, 0.375f, 0.5f};
        for (std::uint32_t z = 0; z < 4; ++z) {
            for (std::uint32_t x = 0; x < 4; ++x) {
                const std::array<float, 2> &uv = plan.uvs[z * 4 + x];
                REQUIRE(uv[0] == Approx(expected[x]));
                REQUIRE(uv[1] == Approx(expected[z]));
            }
        }
    }

    SECTION("chunk-boundary vertex belongs to the next chunk (u/v = 0)") {
        // Sample origin (8,8) is world (-15872,-15872), exactly a chunk
        // corner: the first row/column sits at u/v = 0 of the next chunk.
        const TerrainHeightfield field = parse_pattern_field();
        auto planned = jc_terrain_plan_patch(field, 8, 8, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        REQUIRE(plan.uvs[0][0] == 0.0f);
        REQUIRE(plan.uvs[0][1] == 0.0f);
        REQUIRE(plan.uvs[1][0] == Approx(0.125f));
        REQUIRE(plan.uvs[4][1] == Approx(0.125f));
    }

    SECTION("patch crossing a chunk edge splits at the boundary") {
        // Sample origin (7,0): world x starts at -15936 (local 448 m), so the
        // 192 m patch crosses the 512 m chunk edge: u = 0.875 then 0.0, 0.125,
        // 0.25 of the next chunk.
        const TerrainHeightfield field = parse_pattern_field();
        auto planned = jc_terrain_plan_patch(field, 7, 0, 4, 4, TerrainSourceSlot::Drawn);
        REQUIRE(planned.has_value());
        const TerrainPatchPlan &plan = planned.value();
        const float expected_u[] = {0.875f, 0.0f, 0.125f, 0.25f};
        for (std::uint32_t x = 0; x < 4; ++x)
            REQUIRE(plan.uvs[x][0] == Approx(expected_u[x]));
        // UVs stay in [0,1) everywhere.
        for (const std::array<float, 2> &uv : plan.uvs) {
            REQUIRE((uv[0] >= 0.0f && uv[0] < 1.0f));
            REQUIRE((uv[1] >= 0.0f && uv[1] < 1.0f));
        }
    }
}

TEST_CASE("terrain plan: malformed fields and bad patches reject") {
    SECTION("a truncated grid is malformed") {
        TerrainHeightfield bad;
        bad.samples.resize(10); // not 262,144 samples
        auto planned = jc_terrain_plan_patch(bad, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(planned.has_value());
        REQUIRE(planned.error().code == JCErrorCode::malformed);
        REQUIRE(std::string_view(planned.error().source) == "terrain");
    }

    SECTION("a non-finite or non-positive frame rejects") {
        TerrainHeightfield nan_origin = parse_pattern_field();
        nan_origin.origin_x = std::numeric_limits<float>::quiet_NaN();
        auto planned = jc_terrain_plan_patch(nan_origin, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(planned.has_value());
        REQUIRE(planned.error().code == JCErrorCode::invalid_argument);

        TerrainHeightfield nan_cell = parse_pattern_field();
        nan_cell.cell_size = std::numeric_limits<float>::quiet_NaN();
        planned = jc_terrain_plan_patch(nan_cell, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(planned.has_value());
        REQUIRE(planned.error().code == JCErrorCode::invalid_argument);

        TerrainHeightfield zero_cell = parse_pattern_field();
        zero_cell.cell_size = 0.0f;
        planned = jc_terrain_plan_patch(zero_cell, 0, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(planned.has_value());
        REQUIRE(planned.error().code == JCErrorCode::invalid_argument);
    }

    SECTION("patches leaving the grid or too small reject, never wrap") {
        const TerrainHeightfield field = parse_pattern_field();
        // Leaves the 512x512 grid (jc_terrain_patch_indices rule).
        auto leaves_x = jc_terrain_plan_patch(field, 511, 0, 3, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(leaves_x.has_value());
        REQUIRE(leaves_x.error().code == JCErrorCode::invalid_argument);
        auto leaves_both = jc_terrain_plan_patch(field, 1, 1, kTerrainGridWidth, kTerrainGridHeight,
                                                 TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(leaves_both.has_value());
        REQUIRE(leaves_both.error().code == JCErrorCode::invalid_argument);
        // Origin outside the grid.
        auto past_origin =
            jc_terrain_plan_patch(field, kTerrainGridWidth, 0, 2, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(past_origin.has_value());
        REQUIRE(past_origin.error().code == JCErrorCode::invalid_argument);
        // Smaller than 2x2 samples (no cell).
        auto too_small = jc_terrain_plan_patch(field, 0, 0, 1, 2, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(too_small.has_value());
        REQUIRE(too_small.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("terrain plan: identical input yields identical bytes") {
    const TerrainHeightfield field = parse_pattern_field();
    auto first = jc_terrain_plan_patch(field, 3, 7, 6, 5, TerrainSourceSlot::Drawn);
    auto second = jc_terrain_plan_patch(field, 3, 7, 6, 5, TerrainSourceSlot::Drawn);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(first.value().positions == second.value().positions);
    REQUIRE(first.value().normals == second.value().normals);
    REQUIRE(first.value().uvs == second.value().uvs);
    REQUIRE(first.value().indices == second.value().indices);
    // Also across separate parses of the same bytes.
    auto third = jc_terrain_plan_patch(parse_pattern_field(), 3, 7, 6, 5, TerrainSourceSlot::Drawn);
    REQUIRE(third.has_value());
    REQUIRE(third.value().positions == first.value().positions);
    REQUIRE(third.value().normals == first.value().normals);
}

TEST_CASE("terrain plan: provenance labels follow the grid and the model") {
    const TerrainHeightfield field = parse_pattern_field();
    auto planned = jc_terrain_plan_patch(field, 0, 0, 4, 4, TerrainSourceSlot::Drawn);
    REQUIRE(planned.has_value());
    const TerrainPatchPlan &plan = planned.value();
    REQUIRE(plan.grid_provenance == JCProvenance::decoded);
    REQUIRE(plan.scale_provenance == JCProvenance::decoded); // kDrawnU16 default
    REQUIRE(plan.slot == TerrainSourceSlot::Drawn);
    REQUIRE(plan.model == TerrainHeightModel::kDrawnU16);
    REQUIRE(std::string_view(jc_terrain_height_model_name(plan.model)) == "drawn-u16");
    REQUIRE(std::string_view(jc_terrain_source_slot_name(plan.slot)) == "drawn");
}
