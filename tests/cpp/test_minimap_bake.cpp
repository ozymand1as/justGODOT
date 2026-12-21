// Minimap world-data bake tests (docs/known-gaps-plan.md C5;
// src/runtime/minimap_bake.hpp). Synthetic heightfield/roads/coverage/
// footprints only in the base run: no corpus, no Godot, no wall clock, no
// randomness, no original assets. The last TEST_CASE is the opt-in corpus bake
// (JC_GAME_ROOT) and skips itself when the variable is unset.
//
// Covers: the decoded grid and ocean base, layer provenance rows, terrain +
// slope coverage, water from the decoded level and from caller coverage,
// road strokes, building footprints, deterministic hash across runs, hash
// sensitivity per source, the camera-relative tile window and its hash, and
// input validation.
#include "runtime/minimap_bake.hpp"

#include "archive/archive_reader.hpp"
#include "assets/rds_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using namespace just_godot;

namespace {

// A 512x512 heightfield with a smooth hill around the centre and a low
// western shelf under the decoded 70 m sea level.
TerrainHeightfield synthetic_heightfield() {
    TerrainHeightfield field;
    field.samples.resize(kTerrainGridSampleCount);
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x) {
            const double dx = static_cast<double>(x) - 256.0;
            const double dz = static_cast<double>(z) - 256.0;
            const double hill = 2000.0 * std::exp(-(dx * dx + dz * dz) / (80.0 * 80.0));
            const double shelf = x < 100 ? 300.0 : 0.0;
            const double sample = 2600.0 + hill - shelf;
            field.samples[static_cast<std::size_t>(z) * kTerrainGridWidth + x] =
                static_cast<std::uint16_t>(std::lround(sample));
        }
    }
    return field;
}

RdsSpline synthetic_road() {
    RdsSpline spline;
    spline.name = "synthetic_road";
    spline.width = 8;
    spline.points.push_back(RdsPoint{-2000.0f, 80.0f, -500.0f, 0.5f});
    spline.points.push_back(RdsPoint{0.0f, 90.0f, 0.0f, 0.5f});
    spline.points.push_back(RdsPoint{2000.0f, 100.0f, 500.0f, 0.5f});
    return spline;
}

JcMinimapWaterCoverage synthetic_coverage(std::vector<std::uint8_t> &storage) {
    JcMinimapWaterCoverage coverage;
    coverage.width = 128;
    coverage.height = 128;
    storage.assign(static_cast<std::size_t>(coverage.width) * coverage.height, 0);
    for (std::uint32_t z = 0; z < coverage.height; ++z) {
        for (std::uint32_t x = 0; x < coverage.width; ++x) {
            // Eastern half is water.
            storage[static_cast<std::size_t>(z) * coverage.width + x] =
                x >= coverage.width / 2 ? 255 : 0;
        }
    }
    coverage.samples = std::span<const std::uint8_t>(storage);
    return coverage;
}

struct SyntheticSources {
    TerrainHeightfield field = synthetic_heightfield();
    RdsSpline road = synthetic_road();
    std::vector<std::uint8_t> coverage_storage;
    JcMinimapWaterCoverage coverage = synthetic_coverage(coverage_storage);
    std::vector<JcMinimapFootprint> footprints{{2000.0, -2000.0, 500.0, 300.0, 0.0}};

    JcMinimapBakeInput input() const {
        JcMinimapBakeInput in;
        in.heightfield = &field;
        in.roads = std::span<const RdsSpline>(&road, 1);
        in.water = coverage;
        in.footprints = std::span<const JcMinimapFootprint>(footprints);
        return in;
    }
};

JcMinimapBake bake_synthetic(const SyntheticSources &sources) {
    JCResult<JcMinimapBake> baked = jc_bake_minimap(sources.input());
    REQUIRE(baked.has_value());
    return std::move(baked).value();
}

const JcMinimapBakeLayerReport &layer_of(const JcMinimapBake &bake, JcMinimapBakeLayer layer) {
    for (const JcMinimapBakeLayerReport &row : bake.layers) {
        if (row.layer == layer) {
            return row;
        }
    }
    REQUIRE(false);
    return bake.layers.front();
}

} // namespace

// --- grid + determinism -----------------------------------------------------------

TEST_CASE("minimap bake uses the decoded grid and ocean base", "[minimap][bake]") {
    JcMinimapBake empty = jc_bake_minimap(JcMinimapBakeInput{}).value();
    REQUIRE(empty.width == 512);
    REQUIRE(empty.height == 512);
    REQUIRE(empty.rgba.size() == 512u * 512u * 4u);
    REQUIRE(empty.layers.size() == 4);
    for (const JcMinimapBakeLayerReport &row : empty.layers) {
        REQUIRE(row.covered_texels == 0);
        REQUIRE(row.provenance == JcHudProvenance::native);
        REQUIRE(!row.source.empty());
        REQUIRE(!row.evidence.empty());
    }
    // No source: every texel is the decoded ocean fallback colour.
    const JcMinimapRasterPlan &raster = jc_minimap_raster_plan();
    std::size_t ocean_mismatches = 0;
    for (std::size_t i = 0; i < empty.rgba.size(); i += 4) {
        if (empty.rgba[i] != raster.ocean_r || empty.rgba[i + 1] != raster.ocean_g ||
            empty.rgba[i + 2] != raster.ocean_b || empty.rgba[i + 3] != 255) {
            ++ocean_mismatches;
        }
    }
    REQUIRE(ocean_mismatches == 0);
    REQUIRE(empty.hash != 0);
    REQUIRE(jc_minimap_bake_hash(empty) == empty.hash);
}

TEST_CASE("minimap bake is deterministic across runs", "[minimap][bake]") {
    const SyntheticSources first_sources;
    const SyntheticSources second_sources;
    const JcMinimapBake first = bake_synthetic(first_sources);
    const JcMinimapBake second = bake_synthetic(second_sources);
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.rgba == second.rgba);
    REQUIRE(first.layers.size() == second.layers.size());
    for (std::size_t i = 0; i < first.layers.size(); ++i) {
        REQUIRE(first.layers[i].texel_hash == second.layers[i].texel_hash);
        REQUIRE(first.layers[i].covered_texels == second.layers[i].covered_texels);
    }
    REQUIRE(first.hash != 0);
    REQUIRE(jc_minimap_bake_hash(first) == first.hash);
}

// --- layers -----------------------------------------------------------------------

TEST_CASE("minimap bake layers carry provenance and coverage", "[minimap][bake]") {
    const SyntheticSources sources;
    const JcMinimapBake bake = bake_synthetic(sources);
    REQUIRE(bake.layers.size() == 4);
    for (std::size_t i = 0; i < bake.layers.size(); ++i) {
        REQUIRE(static_cast<std::size_t>(bake.layers[i].layer) == i);
        REQUIRE(std::string(jc_minimap_bake_layer_name(bake.layers[i].layer)) ==
                bake.layers[i].name);
        REQUIRE(bake.layers[i].provenance == JcHudProvenance::native);
        REQUIRE(bake.layers[i].texel_hash != 0);
    }
    // The heightfield covers every texel of the decoded grid.
    REQUIRE(layer_of(bake, JcMinimapBakeLayer::terrain).covered_texels == 512u * 512u);
    // The eastern-half coverage paints water, the road crosses the map and the
    // footprint covers its rectangle.
    REQUIRE(layer_of(bake, JcMinimapBakeLayer::water).covered_texels > 1000);
    REQUIRE(layer_of(bake, JcMinimapBakeLayer::roads).covered_texels > 10);
    REQUIRE(layer_of(bake, JcMinimapBakeLayer::footprints).covered_texels > 10);

    // Every layer actually changed pixels away from the ocean base.
    const JcMinimapRasterPlan &raster = jc_minimap_raster_plan();
    std::size_t changed = 0;
    for (std::size_t i = 0; i < bake.rgba.size(); i += 4) {
        if (bake.rgba[i] != raster.ocean_r || bake.rgba[i + 1] != raster.ocean_g ||
            bake.rgba[i + 2] != raster.ocean_b) {
            ++changed;
        }
    }
    REQUIRE(changed > 1000);
}

TEST_CASE("minimap bake water comes from the decoded level without coverage", "[minimap][bake]") {
    TerrainHeightfield field = synthetic_heightfield();
    JcMinimapBakeInput input;
    input.heightfield = &field;
    const JcMinimapBake bake = jc_bake_minimap(input).value();
    REQUIRE(layer_of(bake, JcMinimapBakeLayer::water).covered_texels > 0);
    // All-zero coverage: no water texel, but the heightfield still bakes.
    std::vector<std::uint8_t> zeros(128u * 128u, 0);
    JcMinimapWaterCoverage coverage;
    coverage.samples = std::span<const std::uint8_t>(zeros);
    coverage.width = 128;
    coverage.height = 128;
    input.water = coverage;
    const JcMinimapBake dry = jc_bake_minimap(input).value();
    REQUIRE(layer_of(dry, JcMinimapBakeLayer::water).covered_texels == 0);
    REQUIRE(layer_of(dry, JcMinimapBakeLayer::terrain).covered_texels == 512u * 512u);
    REQUIRE(dry.hash != bake.hash);
}

// --- hash sensitivity -------------------------------------------------------------

TEST_CASE("minimap bake hash is sensitive to every source", "[minimap][bake]") {
    const SyntheticSources sources;
    const JcMinimapBake base = bake_synthetic(sources);

    {
        SyntheticSources changed = sources;
        changed.field.samples[static_cast<std::size_t>(256) * 512 + 256] += 1000;
        REQUIRE(bake_synthetic(changed).hash != base.hash);
    }
    {
        SyntheticSources changed = sources;
        changed.road.points[1].x += 100.0f;
        REQUIRE(bake_synthetic(changed).hash != base.hash);
    }
    {
        SyntheticSources changed = sources;
        changed.coverage_storage[0] = 255;
        changed.coverage.samples = std::span<const std::uint8_t>(changed.coverage_storage);
        REQUIRE(bake_synthetic(changed).hash != base.hash);
    }
    {
        SyntheticSources changed = sources;
        changed.footprints[0].half_x += 64.0;
        REQUIRE(bake_synthetic(changed).hash != base.hash);
    }
}

// --- camera-relative tile window -----------------------------------------------------

TEST_CASE("minimap tile window is camera-relative and clamped", "[minimap][bake]") {
    const JcMinimapTileWindow full = jc_minimap_tile_window(0.0, 0.0);
    REQUIRE(full.x == 0);
    REQUIRE(full.y == 0);
    REQUIRE(full.w == 512);
    REQUIRE(full.h == 512);

    // Two tiles: centred on the camera's tile (0 is tile 4), so the window
    // starts one tile back.
    const JcMinimapTileWindow two = jc_minimap_tile_window(0.0, 0.0, 2, 2);
    REQUIRE(two.x == 3 * kJcMinimapTileTexels);
    REQUIRE(two.y == 3 * kJcMinimapTileTexels);
    REQUIRE(two.w == 2 * kJcMinimapTileTexels);
    REQUIRE(two.h == 2 * kJcMinimapTileTexels);

    // At the south-west corner the window clamps to the grid.
    const JcMinimapTileWindow corner = jc_minimap_tile_window(-16384.0, -16384.0, 2, 2);
    REQUIRE(corner.x == 0);
    REQUIRE(corner.y == 0);

    // At the north-east corner it clamps to the far edge.
    const JcMinimapTileWindow far = jc_minimap_tile_window(16383.0, 16383.0, 2, 2);
    REQUIRE(far.x == 512 - 128);
    REQUIRE(far.y == 512 - 128);

    // A non-finite camera is the full grid; a zero tile count clamps to one.
    const JcMinimapTileWindow invalid = jc_minimap_tile_window(std::nan(""), 0.0);
    REQUIRE(invalid.x == 0);
    REQUIRE(invalid.w == 512);
    const JcMinimapTileWindow one = jc_minimap_tile_window(0.0, 0.0, 0, 0);
    REQUIRE(one.w == kJcMinimapTileTexels);
    REQUIRE(one.h == kJcMinimapTileTexels);

    // The window hash is a function of the rect and its pixels only.
    const SyntheticSources sources;
    const JcMinimapBake bake = bake_synthetic(sources);
    REQUIRE(jc_minimap_window_hash(bake, full) == jc_minimap_window_hash(bake, full));
    REQUIRE(jc_minimap_window_hash(bake, two) != jc_minimap_window_hash(bake, full));
    const JcMinimapTileWindow shifted = jc_minimap_tile_window(4096.0, 0.0, 2, 2);
    REQUIRE(jc_minimap_window_hash(bake, shifted) != jc_minimap_window_hash(bake, two));
}

// --- validation -------------------------------------------------------------------

TEST_CASE("minimap bake validates its inputs", "[minimap][bake]") {
    JcMinimapBakeInput input;
    TerrainHeightfield short_field;
    short_field.samples.resize(16);
    input.heightfield = &short_field;
    REQUIRE_FALSE(jc_bake_minimap(input).has_value());

    input = JcMinimapBakeInput{};
    TerrainHeightfield zero_cell = synthetic_heightfield();
    zero_cell.cell_size = 0.0f;
    input.heightfield = &zero_cell;
    REQUIRE_FALSE(jc_bake_minimap(input).has_value());

    input = JcMinimapBakeInput{};
    std::vector<std::uint8_t> bytes(4, 0);
    input.water.samples = std::span<const std::uint8_t>(bytes);
    input.water.width = 3;
    input.water.height = 3; // 4 samples != 9
    REQUIRE_FALSE(jc_bake_minimap(input).has_value());

    input = JcMinimapBakeInput{};
    input.water_level_m = std::nan("");
    REQUIRE_FALSE(jc_bake_minimap(input).has_value());

    input = JcMinimapBakeInput{};
    const JcMinimapFootprint bad{0.0, 0.0, std::nan(""), 1.0, 0.0};
    input.footprints = std::span<const JcMinimapFootprint>(&bad, 1);
    REQUIRE_FALSE(jc_bake_minimap(input).has_value());
}

// --- corpus bake (opt-in) ------------------------------------------------------------

TEST_CASE("corpus: shipped heightfield and jun roads bake deterministically",
          "[minimap][bake][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const JCResult<ArchiveReader> reader_result = ArchiveReader::open_directory(dir);
    REQUIRE(reader_result.has_value());
    const ArchiveReader &reader = reader_result.value();

    const auto heights_record = reader.find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(heights_record.has_value());
    const JCResult<std::vector<std::uint8_t>> payload = reader.read_payload(*heights_record);
    REQUIRE(payload.has_value());
    const JCResult<TerrainHeightfield> field =
        jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    REQUIRE(field.has_value());

    // First jun<island>.rds in record/entry order: a deterministic corpus
    // road graph. The bake only needs the splines.
    RdsFile roads;
    bool roads_present = false;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> sarc = reader.list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const SarcEntry &entry : sarc.value()) {
            std::string base = entry.name;
            const std::size_t slash = base.find_last_of("/\\");
            if (slash != std::string::npos) {
                base = base.substr(slash + 1);
            }
            for (char &character : base) {
                character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
            }
            if (base.rfind("jun", 0) != 0 || base.size() < 4 ||
                base.substr(base.size() - 4) != ".rds") {
                continue;
            }
            const JCResult<std::vector<std::uint8_t>> bytes =
                reader.read_entry_bounded(record, entry.name);
            if (!bytes) {
                continue;
            }
            const JCResult<RdsFile> parsed = jc_parse_rds_file(bytes.value(), entry.name);
            if (!parsed) {
                continue;
            }
            roads = std::move(parsed).value();
            roads_present = true;
            break;
        }
        if (roads_present) {
            break;
        }
    }
    REQUIRE(roads_present);

    JcMinimapBakeInput input;
    input.heightfield = &field.value();
    input.roads = std::span<const RdsSpline>(roads.splines);
    const JcMinimapBake first = jc_bake_minimap(input).value();
    const JcMinimapBake second = jc_bake_minimap(input).value();
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.rgba == second.rgba);
    REQUIRE(layer_of(first, JcMinimapBakeLayer::terrain).covered_texels == 512u * 512u);
    REQUIRE(layer_of(first, JcMinimapBakeLayer::roads).covered_texels > 0);
    REQUIRE(layer_of(first, JcMinimapBakeLayer::water).covered_texels > 0);
    WARN("corpus minimap bake hash: " + std::to_string(first.hash) + " (roads " +
         std::to_string(layer_of(first, JcMinimapBakeLayer::roads).covered_texels) +
         " texels, water " +
         std::to_string(layer_of(first, JcMinimapBakeLayer::water).covered_texels) + " texels)");
}
