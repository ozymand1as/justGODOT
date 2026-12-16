// GlobalHeights heightfield reader tests: synthetic byte fixtures only, so
// the suite is CI-safe without the original installation. Fixture layouts
// follow docs/decoding-reference.md section 5.1. The optional full-corpus
// check is an opt-in TEST_CASE at the bottom that skips itself when
// JC_GAME_ROOT is unset.
#include "archive/archive_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// Builds a complete 524,288-byte GlobalHeights payload from a per-sample
// accessor: row-major samples[z*512+x], little-endian u16 (docs section 5.1).
Bytes grid_with(const std::function<std::uint16_t(std::uint32_t, std::uint32_t)> &at) {
    Bytes bytes;
    bytes.reserve(kTerrainGridBytes);
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x) {
            const std::uint16_t value = at(x, z);
            bytes.push_back(static_cast<std::uint8_t>(value & 0xFFu));
            bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
        }
    }
    return bytes;
}

// Grid with a handful of known nodes and zero elsewhere (bilinear fixtures).
Bytes bilinear_grid() {
    return grid_with([](std::uint32_t x, std::uint32_t z) {
        if (x == 0 && z == 0)
            return static_cast<std::uint16_t>(1000);
        if (x == 1 && z == 0)
            return static_cast<std::uint16_t>(2000);
        if (x == 0 && z == 1)
            return static_cast<std::uint16_t>(3000);
        if (x == 1 && z == 1)
            return static_cast<std::uint16_t>(4000);
        if (x == 511 && z == 511)
            return static_cast<std::uint16_t>(8000);
        return static_cast<std::uint16_t>(0);
    });
}

TerrainHeightfield parse_or_fail(const Bytes &bytes) {
    auto result = jc_parse_global_heights(bytes, "synthetic");
    REQUIRE(result);
    return result.value();
}

} // namespace

// --- Grid parse: valid / short / oversized (docs section 5.1) ---------------

TEST_CASE("terrain: GlobalHeights grid parses 512×512 LE u16 row-major") {
    const Bytes bytes = grid_with([](std::uint32_t x, std::uint32_t z) {
        if (x == 0 && z == 0)
            return static_cast<std::uint16_t>(0x1234);
        if (x == 1 && z == 0)
            return static_cast<std::uint16_t>(0x00FF);
        if (x == 0 && z == 1)
            return static_cast<std::uint16_t>(0xABCD);
        return static_cast<std::uint16_t>(0);
    });
    REQUIRE(bytes.size() == 524288);

    auto result = jc_parse_global_heights(bytes, "GlobalHeights.raw");
    REQUIRE(result);
    const TerrainHeightfield &field = result.value();
    REQUIRE(field.provenance == JCProvenance::decoded);
    REQUIRE(field.samples.size() == 262144);
    // Row-major samples[z*512+x], little-endian: byte 34 12 -> 0x1234.
    REQUIRE(field.samples[0] == 0x1234);
    REQUIRE(field.samples[1] == 0x00FF);
    REQUIRE(field.samples[512] == 0xABCD);
    REQUIRE(field.samples[262143] == 0);
    // Fixed decoded geometry.
    REQUIRE(field.origin_x == Approx(-16384.0f));
    REQUIRE(field.origin_z == Approx(-16384.0f));
    REQUIRE(field.cell_size == Approx(64.0f));
    REQUIRE(field.record_id == 0);
    // Every slot defaults to kDrawnU16 (rework M72).
    REQUIRE(field.sources.model(TerrainSourceSlot::Drawn) == TerrainHeightModel::kDrawnU16);
    REQUIRE(field.sources.model(TerrainSourceSlot::Ground) == TerrainHeightModel::kDrawnU16);
    REQUIRE(field.sources.model(TerrainSourceSlot::Physics) == TerrainHeightModel::kDrawnU16);
    REQUIRE(field.sources.model(TerrainSourceSlot::Planner) == TerrainHeightModel::kDrawnU16);
    REQUIRE(field.sources.model(TerrainSourceSlot::Cache) == TerrainHeightModel::kDrawnU16);
}

TEST_CASE("terrain: grid parse rejects short and oversized payloads") {
    const Bytes full =
        grid_with([](std::uint32_t, std::uint32_t) { return static_cast<std::uint16_t>(0); });
    REQUIRE(full.size() == kTerrainGridBytes);

    SECTION("empty input") {
        auto result = jc_parse_global_heights({}, "GlobalHeights.raw");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("short") != std::string::npos);
    }
    SECTION("one byte short") {
        Bytes short_payload(full.begin(), full.begin() + 524287);
        auto result = jc_parse_global_heights(short_payload, "GlobalHeights.raw");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().source == "GlobalHeights.raw");
        REQUIRE(result.error().reason.find("524288") != std::string::npos);
        REQUIRE(result.error().reason.find("short") != std::string::npos);
    }
    SECTION("one byte oversized") {
        Bytes oversized = full;
        oversized.push_back(0);
        auto result = jc_parse_global_heights(oversized, "GlobalHeights.raw");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("oversized") != std::string::npos);
    }
    SECTION("default source label") {
        auto result = jc_parse_global_heights(full);
        REQUIRE(result); // the valid payload parses under the default label
    }
}

// --- Scale models: separate, exact values (docs section 5.1) ----------------

TEST_CASE("terrain: scale models keep separate exact values") {
    // 4660 = 0x1234: high byte 18, low byte 52. The three documented models
    // must not converge: drawn 126.92607, rework 127.421875, guest 126.000009.
    REQUIRE(jc_terrain_scale_sample(4660, TerrainHeightModel::kDrawnU16) ==
            Approx(126.92607f).margin(0.0005f));
    REQUIRE(jc_terrain_scale_sample(4660, TerrainHeightModel::kReworkU16) ==
            Approx(127.421875f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(4660, TerrainHeightModel::kGuestByte) ==
            Approx(126.000009f).margin(0.0001f));

    // Power-of-two sample: drawn 6.9727626 (= 256*1785/65535), rework exactly
    // 7.0, guest exactly 7.0000005 (byte 1).
    REQUIRE(jc_terrain_scale_sample(256, TerrainHeightModel::kDrawnU16) ==
            Approx(6.9727626f).margin(0.00001f));
    REQUIRE(jc_terrain_scale_sample(256, TerrainHeightModel::kReworkU16) ==
            Approx(7.0f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(256, TerrainHeightModel::kGuestByte) ==
            Approx(7.0000005f).margin(0.0f));

    // Sub-byte sample: the guest truncation zeroes it, the u16 models do not.
    REQUIRE(jc_terrain_scale_sample(255, TerrainHeightModel::kGuestByte) ==
            Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(255, TerrainHeightModel::kDrawnU16) ==
            Approx(6.945525f).margin(0.00001f));

    // Full scale: drawn pins the 1785 m range, rework runs 0.39% high, guest
    // lands on 255*7.0000005.
    REQUIRE(jc_terrain_scale_sample(65535, TerrainHeightModel::kDrawnU16) ==
            Approx(1785.0f).margin(0.01f));
    REQUIRE(jc_terrain_scale_sample(65535, TerrainHeightModel::kReworkU16) ==
            Approx(1791.97265625f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(65535, TerrainHeightModel::kGuestByte) ==
            Approx(1785.0001275f).margin(0.001f));
    REQUIRE(jc_terrain_scale_sample(0, TerrainHeightModel::kDrawnU16) == Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(0, TerrainHeightModel::kReworkU16) ==
            Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_scale_sample(0, TerrainHeightModel::kGuestByte) ==
            Approx(0.0f).margin(0.0f));

    // The ×256-form field constant: 1785*256/65535 ≈ 6.9728 (docs section 5.1).
    REQUIRE(kTerrainHeightScale == Approx(6.9728f).margin(0.0001f));
    REQUIRE(kTerrainHeightScale == Approx(1785.0f * 256.0f / 65535.0f).margin(0.0f));
    // The per-model constants stay distinct: 7/256 ≠ 1785/65535.
    REQUIRE(kTerrainReworkU16Scale != Approx(kTerrainDrawnU16Scale).margin(0.0f));
}

TEST_CASE("terrain: model names and provenance labels") {
    REQUIRE(std::string_view(jc_terrain_height_model_name(TerrainHeightModel::kDrawnU16)) ==
            "drawn-u16");
    REQUIRE(std::string_view(jc_terrain_height_model_name(TerrainHeightModel::kReworkU16)) ==
            "rework-u16");
    REQUIRE(std::string_view(jc_terrain_height_model_name(TerrainHeightModel::kGuestByte)) ==
            "guest-byte");
    REQUIRE(jc_terrain_height_model_from_name("drawn-u16") == TerrainHeightModel::kDrawnU16);
    REQUIRE(jc_terrain_height_model_from_name("rework-u16") == TerrainHeightModel::kReworkU16);
    REQUIRE(jc_terrain_height_model_from_name("guest-byte") == TerrainHeightModel::kGuestByte);
    REQUIRE_FALSE(jc_terrain_height_model_from_name("guest_byte").has_value());
    REQUIRE_FALSE(jc_terrain_height_model_from_name("").has_value());

    // kDrawnU16 is the production (decoded) path; kReworkU16 and kGuestByte
    // are named native configurations (kGuestByte usage is native/A-B).
    REQUIRE(jc_terrain_height_model_provenance(TerrainHeightModel::kDrawnU16) ==
            JCProvenance::decoded);
    REQUIRE(jc_terrain_height_model_provenance(TerrainHeightModel::kReworkU16) ==
            JCProvenance::native);
    REQUIRE(jc_terrain_height_model_provenance(TerrainHeightModel::kGuestByte) ==
            JCProvenance::native);
}

// --- Source selector (docs section 5.1 rework M72, plan section 5.3) --------

TEST_CASE("terrain: source selector defaults every slot to kDrawnU16") {
    TerrainSourceSelector selector;
    REQUIRE(selector.model(TerrainSourceSlot::Drawn) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Ground) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Physics) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Planner) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Cache) == TerrainHeightModel::kDrawnU16);

    // Slots are independent: switching one subsystem to kGuestByte (A/B
    // research) leaves the other four on the production default.
    selector.set_model(TerrainSourceSlot::Physics, TerrainHeightModel::kGuestByte);
    REQUIRE(selector.model(TerrainSourceSlot::Physics) == TerrainHeightModel::kGuestByte);
    REQUIRE(selector.model(TerrainSourceSlot::Drawn) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Ground) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Planner) == TerrainHeightModel::kDrawnU16);
    REQUIRE(selector.model(TerrainSourceSlot::Cache) == TerrainHeightModel::kDrawnU16);

    // The rework alternative is its own config value, never merged.
    selector.set_model(TerrainSourceSlot::Planner, TerrainHeightModel::kReworkU16);
    REQUIRE(selector.model(TerrainSourceSlot::Planner) == TerrainHeightModel::kReworkU16);
    REQUIRE(selector.model(TerrainSourceSlot::Physics) == TerrainHeightModel::kGuestByte);
}

TEST_CASE("terrain: source slot names round-trip") {
    REQUIRE(std::string_view(jc_terrain_source_slot_name(TerrainSourceSlot::Drawn)) == "drawn");
    REQUIRE(std::string_view(jc_terrain_source_slot_name(TerrainSourceSlot::Ground)) == "ground");
    REQUIRE(std::string_view(jc_terrain_source_slot_name(TerrainSourceSlot::Physics)) == "physics");
    REQUIRE(std::string_view(jc_terrain_source_slot_name(TerrainSourceSlot::Planner)) == "planner");
    REQUIRE(std::string_view(jc_terrain_source_slot_name(TerrainSourceSlot::Cache)) == "cache");
    REQUIRE(jc_terrain_source_slot_from_name("drawn") == TerrainSourceSlot::Drawn);
    REQUIRE(jc_terrain_source_slot_from_name("cache") == TerrainSourceSlot::Cache);
    REQUIRE_FALSE(jc_terrain_source_slot_from_name("Drawn").has_value());
    REQUIRE_FALSE(jc_terrain_source_slot_from_name("slot").has_value());
}

TEST_CASE("terrain: bilinear honors per-slot models (A/B research path)") {
    const TerrainHeightfield field = parse_or_fail(bilinear_grid());
    // Center of cell (0,0): world (origin+32, origin+32) -> fx = fz = 0.5.
    const float center_x = kTerrainOriginX + 32.0f;
    const float center_z = kTerrainOriginZ + 32.0f;

    // kDrawnU16 (default): four-node blend 2500 -> 2500*1785/65535.
    auto drawn = jc_terrain_sample_bilinear(field, center_x, center_z, TerrainSourceSlot::Drawn);
    REQUIRE(drawn);
    REQUIRE(drawn.value() == Approx(68.093385f).margin(0.0005f));

    // A/B research: the physics slot on kGuestByte samples the byte grid
    // (bytes 3,7,11,15 -> blend 9 -> 9*7.0000005); the drawn slot is
    // untouched and still u16.
    TerrainHeightfield ab = field;
    ab.sources.set_model(TerrainSourceSlot::Physics, TerrainHeightModel::kGuestByte);
    auto guest = jc_terrain_sample_bilinear(ab, center_x, center_z, TerrainSourceSlot::Physics);
    REQUIRE(guest);
    REQUIRE(guest.value() == Approx(63.000004f).margin(0.0001f));
    auto still_drawn = jc_terrain_sample_bilinear(ab, center_x, center_z, TerrainSourceSlot::Drawn);
    REQUIRE(still_drawn);
    REQUIRE(still_drawn.value() == Approx(68.093385f).margin(0.0005f));

    // The rework alternative is selectable per slot too.
    TerrainHeightfield rework_field = field;
    rework_field.sources.set_model(TerrainSourceSlot::Cache, TerrainHeightModel::kReworkU16);
    auto rework =
        jc_terrain_sample_bilinear(rework_field, center_x, center_z, TerrainSourceSlot::Cache);
    REQUIRE(rework);
    REQUIRE(rework.value() == Approx(2500.0f * 7.0f / 256.0f).margin(0.001f));
}

// --- Bilinear nodes, edges and errors (docs section 5.1) --------------------

TEST_CASE("terrain: bilinear samples the four nodes and clamps at island edges") {
    const TerrainHeightfield field = parse_or_fail(bilinear_grid());

    SECTION("exact node at the origin corner") {
        // fx = fz = 0 -> node a = 1000 -> 1000*1785/65535.
        auto result = jc_terrain_sample_bilinear(field, kTerrainOriginX, kTerrainOriginZ,
                                                 TerrainSourceSlot::Drawn);
        REQUIRE(result);
        REQUIRE(result.value() == Approx(27.237354f).margin(0.0001f));
    }
    SECTION("far-edge nodes clamp without out-of-bounds reads") {
        // World (16320, 16320) = origin + 511*64: gx = gz = 511 exactly;
        // the neighbour clamps to the last node (8000 -> 8000*1785/65535).
        auto result =
            jc_terrain_sample_bilinear(field, kTerrainOriginX + 511.0f * 64.0f,
                                       kTerrainOriginZ + 511.0f * 64.0f, TerrainSourceSlot::Drawn);
        REQUIRE(result);
        REQUIRE(result.value() == Approx(217.89883f).margin(0.0005f));
    }
    SECTION("just inside the far edge interpolates with clamped neighbours") {
        // World (16319, 16319) -> gx = gz = 510.984375; both neighbours
        // clamp to the last node index. Only node d = (511,511) = 8000 is
        // nonzero, so the blend is 8000 * fx * fz in sample units.
        auto result =
            jc_terrain_sample_bilinear(field, 16319.0f, 16319.0f, TerrainSourceSlot::Drawn);
        REQUIRE(result);
        const float fx = 510.984375f - 510.0f; // 0.984375
        const float expected = 8000.0f * kTerrainDrawnU16Scale * fx * fx;
        REQUIRE(result.value() == Approx(expected).margin(0.002f));
    }
    SECTION("outside the node span is rejected") {
        auto before_origin = jc_terrain_sample_bilinear(field, kTerrainOriginX - 0.5f,
                                                        kTerrainOriginZ, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(before_origin);
        REQUIRE(before_origin.error().code == JCErrorCode::out_of_range);

        // The final 64 m ring (world > 16320) lies outside the node span.
        auto beyond = jc_terrain_sample_bilinear(field, 16384.0f, 0.0f, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(beyond);
        REQUIRE(beyond.error().code == JCErrorCode::out_of_range);
    }
    SECTION("non-finite coordinates are invalid arguments") {
        auto nan_result = jc_terrain_sample_bilinear(field, std::numeric_limits<float>::quiet_NaN(),
                                                     0.0f, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(nan_result);
        REQUIRE(nan_result.error().code == JCErrorCode::invalid_argument);
        auto inf_result = jc_terrain_sample_bilinear(
            field, 0.0f, std::numeric_limits<float>::infinity(), TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(inf_result);
        REQUIRE(inf_result.error().code == JCErrorCode::invalid_argument);
    }
    SECTION("malformed grid is rejected") {
        TerrainHeightfield empty;
        auto result = jc_terrain_sample_bilinear(empty, 0.0f, 0.0f, TerrainSourceSlot::Drawn);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

// --- Triangle split and patch indices (docs section 5.1) --------------------

TEST_CASE("terrain: triangle split is a-b-c when fx+fz <= 1, else b-d-c") {
    // a=(0,0), b=(1,0), c=(0,1), d=(1,1) in cell-fraction space.
    REQUIRE(jc_terrain_cell_triangle(0.2f, 0.3f) == TerrainCellTriangle::Abc);
    REQUIRE(jc_terrain_cell_triangle(0.5f, 0.5f) == TerrainCellTriangle::Abc); // sum exactly 1
    REQUIRE(jc_terrain_cell_triangle(1.0f, 0.0f) == TerrainCellTriangle::Abc); // sum exactly 1
    REQUIRE(jc_terrain_cell_triangle(0.0f, 1.0f) == TerrainCellTriangle::Abc);
    REQUIRE(jc_terrain_cell_triangle(0.8f, 0.9f) == TerrainCellTriangle::Bdc);
    REQUIRE(jc_terrain_cell_triangle(1.0f, 1.0f) == TerrainCellTriangle::Bdc);
}

TEST_CASE("terrain: patch indices are a,b,c and b,d,c per cell") {
    SECTION("3×3 patch emits the exact index sequence") {
        auto result = jc_terrain_patch_indices(0, 0, 3, 3);
        REQUIRE(result);
        // Vertex (x,z) -> z*3+x. Cell (cx,cz): a,b,c,b,d,c.
        const std::vector<std::uint32_t> expected = {
            0, 1, 3, 1, 4, 3, // cell (0,0)
            1, 2, 4, 2, 5, 4, // cell (1,0)
            3, 4, 6, 4, 7, 6, // cell (0,1)
            4, 5, 7, 5, 8, 7, // cell (1,1)
        };
        REQUIRE(result.value() == expected);
    }
    SECTION("offset patch uses patch-local vertex indices") {
        auto result = jc_terrain_patch_indices(2, 1, 2, 2);
        REQUIRE(result);
        // One cell: a=(0,0)=0, b=(1,0)=1, c=(0,1)=2, d=(1,1)=3.
        const std::vector<std::uint32_t> expected = {0, 1, 2, 1, 3, 2};
        REQUIRE(result.value() == expected);
    }
    SECTION("full grid is bounded by the format") {
        auto result = jc_terrain_patch_indices(0, 0, kTerrainGridWidth, kTerrainGridHeight);
        REQUIRE(result);
        REQUIRE(result.value().size() == 511u * 511u * 6u);
        // First and last cells of the full grid. Vertex (x,z) = z*512+x, so
        // the first cell (0,0) is a=0, b=1, c=512, d=513.
        REQUIRE(result.value()[0] == 0);
        REQUIRE(result.value()[1] == 1);
        REQUIRE(result.value()[2] == 512);
        REQUIRE(result.value()[3] == 1);
        REQUIRE(result.value()[4] == 513);
        REQUIRE(result.value()[5] == 512);
        const std::size_t last = result.value().size() - 6;
        REQUIRE(result.value()[last + 0] == 261630); // 510*512+510
        REQUIRE(result.value()[last + 1] == 261631);
        REQUIRE(result.value()[last + 2] == 262142); // 510*512+511
        REQUIRE(result.value()[last + 3] == 261631);
        REQUIRE(result.value()[last + 4] == 262143); // 511*512+511
        REQUIRE(result.value()[last + 5] == 262142);
    }
    SECTION("degenerate or out-of-grid patches are invalid arguments") {
        REQUIRE_FALSE(jc_terrain_patch_indices(0, 0, 1, 5));
        REQUIRE(jc_terrain_patch_indices(0, 0, 1, 5).error().code == JCErrorCode::invalid_argument);
        REQUIRE_FALSE(jc_terrain_patch_indices(511, 0, 2, 2)); // leaves the grid in x
        REQUIRE(jc_terrain_patch_indices(511, 0, 2, 2).error().code ==
                JCErrorCode::invalid_argument);
        REQUIRE_FALSE(jc_terrain_patch_indices(0, 511, 2, 2)); // leaves the grid in z
        REQUIRE_FALSE(jc_terrain_patch_indices(512, 0, 2, 2)); // origin outside the grid
    }
}

// --- 4 m cache block (docs section 5.1) -------------------------------------

TEST_CASE("terrain: cache block 0x808 encode/decode round-trips") {
    TerrainCacheBlock block;
    for (std::size_t i = 0; i < block.header.size(); ++i)
        block.header[i] = static_cast<std::uint8_t>(0xA0 + i);
    for (std::size_t i = 0; i < block.values.size(); ++i)
        block.values[i] = static_cast<std::uint16_t>(i * 7 + 1);

    const Bytes encoded = jc_terrain_encode_cache_block(block);
    REQUIRE(encoded.size() == 0x808);
    // Header preserved verbatim at the front; u16 values little-endian after.
    for (std::size_t i = 0; i < 8; ++i)
        REQUIRE(encoded[i] == static_cast<std::uint8_t>(0xA0 + i));
    REQUIRE(encoded[8] == 0x01); // values[0] = 1
    REQUIRE(encoded[9] == 0x00);
    REQUIRE(encoded[10] == 0x08); // values[1] = 8
    REQUIRE(encoded[11] == 0x00);

    auto decoded = jc_terrain_decode_cache_block(encoded);
    REQUIRE(decoded);
    REQUIRE(decoded.value().header == block.header);
    REQUIRE(decoded.value().values == block.values);
}

TEST_CASE("terrain: cache block decode rejects short and oversized input") {
    SECTION("short") {
        const Bytes short_block(0x807, 0);
        auto result = jc_terrain_decode_cache_block(short_block);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("short") != std::string::npos);
    }
    SECTION("oversized") {
        const Bytes oversized(0x809, 0);
        auto result = jc_terrain_decode_cache_block(oversized);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("oversized") != std::string::npos);
    }
    SECTION("empty") {
        REQUIRE_FALSE(jc_terrain_decode_cache_block({}));
    }
}

TEST_CASE("terrain: cache cell/key/index math") {
    TerrainCacheCell cell;

    SECTION("island origin corner") {
        REQUIRE(jc_terrain_cache_cell(-16384.0f, -16384.0f, cell));
        REQUIRE(cell.block_x == 0);
        REQUIRE(cell.block_z == 0);
        REQUIRE(cell.block_key == 0);
        REQUIRE(cell.cell_x == 0);
        REQUIRE(cell.cell_z == 0);
        REQUIRE(cell.index == 0);
    }
    SECTION("second block, first cell") {
        // local x = 130 -> block 1, block-local 2 -> cell 0; key = 1.
        REQUIRE(jc_terrain_cache_cell(-16384.0f + 130.0f, -16384.0f, cell));
        REQUIRE(cell.block_x == 1);
        REQUIRE(cell.block_key == 1);
        REQUIRE(cell.cell_x == 0);
        REQUIRE(cell.index == 0);
    }
    SECTION("last cell of the first block") {
        // local x = 127 -> block 0, cell 127>>2 = 31.
        REQUIRE(jc_terrain_cache_cell(-16384.0f + 127.0f, -16384.0f, cell));
        REQUIRE(cell.block_x == 0);
        REQUIRE(cell.cell_x == 31);
        REQUIRE(cell.index == 31);
    }
    SECTION("key wraps modulo 32 blocks per axis") {
        // Block (32, 33): key = (32&31) + (33&31)*32 = 0 + 32 = 32.
        REQUIRE(
            jc_terrain_cache_cell(-16384.0f + 32.0f * 128.0f, -16384.0f + 33.0f * 128.0f, cell));
        REQUIRE(cell.block_x == 32);
        REQUIRE(cell.block_z == 33);
        REQUIRE(cell.block_key == 32);
        REQUIRE(cell.cell_x == 0);
        REQUIRE(cell.cell_z == 0);
    }
    SECTION("far island corner clamps into the last cell") {
        REQUIRE(jc_terrain_cache_cell(16383.0f, 16383.0f, cell));
        REQUIRE(cell.block_x == 255);
        REQUIRE(cell.block_z == 255);
        REQUIRE(cell.cell_x == 31);
        REQUIRE(cell.cell_z == 31);
        REQUIRE(cell.index == 31 + 31 * 32);
        REQUIRE(cell.block_key == 31 + 31 * 32);
    }
    SECTION("outside the island or non-finite is rejected, not wrapped") {
        TerrainCacheCell untouched;
        REQUIRE_FALSE(jc_terrain_cache_cell(16384.0f, 0.0f, untouched));
        REQUIRE_FALSE(jc_terrain_cache_cell(-16385.0f, 0.0f, untouched));
        REQUIRE_FALSE(jc_terrain_cache_cell(0.0f, 16384.0f, untouched));
        REQUIRE_FALSE(
            jc_terrain_cache_cell(std::numeric_limits<float>::quiet_NaN(), 0.0f, untouched));
        REQUIRE_FALSE(
            jc_terrain_cache_cell(0.0f, std::numeric_limits<float>::infinity(), untouched));
        REQUIRE(untouched.index == 0); // output untouched on failure
    }
}

TEST_CASE("terrain: cache value heights follow both documented models") {
    // Byte model: value*7/256 (docs section 5.1).
    REQUIRE(jc_terrain_cache_value_to_world(1000, TerrainHeightModel::kGuestByte) ==
            Approx(27.34375f).margin(0.0f));
    REQUIRE(jc_terrain_cache_value_to_world(65535, TerrainHeightModel::kGuestByte) ==
            Approx(1791.97265625f).margin(0.0f));
    // The rework model shares the byte-model value form.
    REQUIRE(jc_terrain_cache_value_to_world(1000, TerrainHeightModel::kReworkU16) ==
            Approx(27.34375f).margin(0.0f));
    // Original-tree model: value*1785/65535.
    REQUIRE(jc_terrain_cache_value_to_world(1000, TerrainHeightModel::kDrawnU16) ==
            Approx(27.237354f).margin(0.0001f));
    REQUIRE(jc_terrain_cache_value_to_world(65535, TerrainHeightModel::kDrawnU16) ==
            Approx(1785.0f).margin(0.01f));
    REQUIRE(jc_terrain_cache_value_to_world(0, TerrainHeightModel::kDrawnU16) ==
            Approx(0.0f).margin(0.0f));
    // The two cache models stay distinct (7/256 ≠ 1785/65535).
    REQUIRE(
        jc_terrain_cache_value_to_world(65535, TerrainHeightModel::kGuestByte) !=
        Approx(jc_terrain_cache_value_to_world(65535, TerrainHeightModel::kDrawnU16)).margin(0.0f));
}

TEST_CASE("terrain: guest fallback quantization truncates and bounds") {
    // world*65535/1785 with truncation: 100.0 -> 3671.428... -> 3671.
    REQUIRE(jc_terrain_guest_fallback_quantize(100.0f) == 3671);
    // 100.5 -> 3689.785... -> 3689 (truncation; rounding would give 3690).
    REQUIRE(jc_terrain_guest_fallback_quantize(100.5f) == 3689);
    // Clamping and non-finite handling.
    REQUIRE(jc_terrain_guest_fallback_quantize(-5.0f) == 0);
    REQUIRE(jc_terrain_guest_fallback_quantize(2000.0f) == 65535);
    REQUIRE(jc_terrain_guest_fallback_quantize(0.0f) == 0);
    REQUIRE(jc_terrain_guest_fallback_quantize(std::numeric_limits<float>::quiet_NaN()) == 0);
    REQUIRE(jc_terrain_guest_fallback_quantize(std::numeric_limits<float>::infinity()) == 0);

    // Documented bound: the round-trip error stays below one quantization
    // step, 1785/65535 ≈ 0.027237 m, while block-fill rounding
    // (guest 0x521c00) remains unexecuted. The margin covers float slack.
    REQUIRE(kTerrainQuantizationStepMeters == Approx(0.027237f).margin(0.000001f));
    for (float world : {0.5f, 1.0f, 17.25f, 100.5f, 500.125f, 1000.75f, 1784.9f}) {
        const std::uint16_t value = jc_terrain_guest_fallback_quantize(world);
        const float round_trip =
            jc_terrain_cache_value_to_world(value, TerrainHeightModel::kDrawnU16);
        REQUIRE(std::abs(world - round_trip) < 0.028f);
    }
}

// --- Guest byte cache and getter (docs section 5.1) -------------------------

TEST_CASE("terrain: guest byte cache is the exact 262144/262144 truncation") {
    const TerrainHeightfield field = parse_or_fail(bilinear_grid());
    auto cache = jc_terrain_guest_byte_cache(field);
    REQUIRE(cache);
    REQUIRE(cache.value().size() == 262144);
    // Every sample truncates with >> 8; nothing else is derived.
    for (std::size_t i = 0; i < 262144; ++i)
        REQUIRE(cache.value()[i] == static_cast<std::uint8_t>(field.samples[i] >> 8));
    REQUIRE(jc_terrain_guest_byte(0x1234) == 0x12);
    REQUIRE(jc_terrain_guest_byte(0x00FF) == 0x00);
    REQUIRE(jc_terrain_guest_byte(0xFFFF) == 0xFF);

    TerrainHeightfield empty;
    REQUIRE_FALSE(jc_terrain_guest_byte_cache(empty));
    REQUIRE(jc_terrain_guest_byte_cache(empty).error().code == JCErrorCode::malformed);
}

TEST_CASE("terrain: guest getter scales bytes and wraps indices like the guest") {
    const TerrainHeightfield field = parse_or_fail(bilinear_grid());
    // (0,0): byte = 1000>>8 = 3 -> 3*7.0000005.
    REQUIRE(jc_terrain_guest_getter(field, 0, 0) == Approx(21.0000015f).margin(0.00001f));
    // (1,0): byte = 2000>>8 = 7 -> 7*7.0000005.
    REQUIRE(jc_terrain_guest_getter(field, 1, 0) == Approx(49.0000035f).margin(0.00001f));
    // The &511 mask wraps negative/oversized indices toroidally:
    // ix = -1 -> x 511 (sample 0); iz = -1 -> z 511 (sample 0); (512,512) -> (0,0).
    REQUIRE(jc_terrain_guest_getter(field, -1, 0) == Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_guest_getter(field, 0, -1) == Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_guest_getter(field, 512, 512) == Approx(21.0000015f).margin(0.00001f));
    // (511,511): byte = 8000>>8 = 31 -> 31*7.0000005.
    REQUIRE(jc_terrain_guest_getter(field, 511, 511) == Approx(31.0f * 7.0000005f).margin(0.001f));

    // Node delta drawn−guest = (u16 & 0xff)/256 * 7 (0–6.9727 m).
    REQUIRE(jc_terrain_drawn_guest_delta(4660) == Approx(1.421875f).margin(0.0f)); // 52/256*7
    REQUIRE(jc_terrain_drawn_guest_delta(0) == Approx(0.0f).margin(0.0f));
    REQUIRE(jc_terrain_drawn_guest_delta(0xFFFF) == Approx(6.97265625f).margin(0.0f)); // 255/256*7
    for (std::uint32_t sample = 0; sample <= 65535u; sample += 997u) {
        const float delta = jc_terrain_drawn_guest_delta(static_cast<std::uint16_t>(sample));
        REQUIRE(delta >= 0.0f);
        REQUIRE(delta <= 6.9727f);
    }

    TerrainHeightfield empty;
    REQUIRE(jc_terrain_guest_getter(empty, 0, 0) == Approx(0.0f).margin(0.0f));
}

// --- Runtime shape (docs section 5.1) ---------------------------------------

TEST_CASE("terrain: runtime shape is 144×144 at 4 m with extent 572×1785×572") {
    const TerrainRuntimeShape shape = jc_terrain_runtime_shape();
    REQUIRE(shape.grid_width == 144);
    REQUIRE(shape.grid_height == 144);
    REQUIRE(shape.cell_size == Approx(4.0f));
    REQUIRE(shape.extent[0] == Approx(572.0f));
    REQUIRE(shape.extent[1] == Approx(1785.0f));
    REQUIRE(shape.extent[2] == Approx(572.0f));
    REQUIRE(shape.wrapper_children == 1);
    REQUIRE_FALSE(shape.has_vertex_buffer);
    REQUIRE_FALSE(shape.has_index_buffer);
    // (grid-1)*cell equals the X/Z extent (docs section 5.1).
    REQUIRE((shape.grid_width - 1) * shape.cell_size == Approx(shape.extent[0]).margin(0.0f));
    REQUIRE(kTerrainRuntimeShapeGridWidth == 144);
    REQUIRE(kTerrainRuntimeShapeGridHeight == 144);
    REQUIRE(kTerrainRuntimeShapeCellSize == Approx(4.0f));
    REQUIRE(kTerrainRuntimeShapeExtentX == Approx(572.0f));
    REQUIRE(kTerrainRuntimeShapeExtentY == Approx(1785.0f));
    REQUIRE(kTerrainRuntimeShapeExtentZ == Approx(572.0f));
    REQUIRE(kTerrainRuntimeShapeWrapperChildren == 1);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) ------------------------

TEST_CASE("corpus: GlobalHeights record 672811098 parses when JC_GAME_ROOT is set",
          "[terrain][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab"))
        dir /= "Archives";
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // The canonical selector is the record id (docs section 5.1): the world
    // surface is a top-level record with no SARC name.
    const auto record = reader.value().find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(record.has_value());
    auto payload = reader.value().read_payload(*record);
    REQUIRE(payload);
    // Exact size: 524,288 bytes = 512×512 LE u16.
    REQUIRE(payload.value().size() == kTerrainGridBytes);

    // Zero-failure parse of the shipped payload.
    auto field = jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    REQUIRE(field);
    REQUIRE(field.value().provenance == JCProvenance::decoded);
    REQUIRE(field.value().samples.size() == kTerrainGridSampleCount);

    // Report a couple of sampled heights under kDrawnU16 (production). The
    // report is accumulated in the loop and INFO'd at test-case scope so
    // Catch2 keeps it with the passing assertions.
    const TerrainHeightfield &heights = field.value();
    std::string report;
    for (const auto &[x, z] :
         {std::pair<std::uint32_t, std::uint32_t>{0, 0}, {256, 256}, {511, 511}}) {
        const std::size_t index = static_cast<std::size_t>(z) * kTerrainGridWidth + x;
        REQUIRE(index < heights.samples.size());
        const std::uint16_t sample = heights.samples[index];
        report += "sample (" + std::to_string(x) + "," + std::to_string(z) +
                  ") u16=" + std::to_string(sample) + " kDrawnU16=" +
                  std::to_string(jc_terrain_scale_sample(sample, TerrainHeightModel::kDrawnU16)) +
                  " m; ";
    }
    INFO(report);
    // And one bilinear height at world (0,0) under the default slot.
    auto center = jc_terrain_sample_bilinear(heights, 0.0f, 0.0f, TerrainSourceSlot::Drawn);
    REQUIRE(center);
    INFO("bilinear world (0,0) kDrawnU16=" << center.value() << " m");
    SUCCEED("GlobalHeights record parsed with zero failures");
}
