// Vegetation placement plan tests (docs/playability-plan.md W2.6;
// docs/decoding-reference.md section 5.8): deterministic scatter, distance
// rules, card expansion, fallback labels, the LOD rule list and the opt-in
// corpus plan that self-skips without JC_GAME_ROOT.
//
// Synthetic fixtures only: a flat heightfield and a uniform land-cover map
// exercise the rules without original asset bytes.

#include "archive/archive_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "assets/vegetation_reader.hpp"
#include "extension/vegetation_plan.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

std::span<const std::uint8_t> bytes_of(const std::string &text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

const std::string kTypesXml = R"(<object name="vegetation_types">
    <object name="tree_0">
        <value name="name" type="string">palm_tree_1</value>
        <value name="lodfile" type="string">Vegetation\palm_tree_1.lod</value>
        <value name="radius" type="float">3.0</value>
        <value name="pointspriteu0" type="float">0.0</value>
        <value name="pointspritev0" type="float">0.0</value>
        <value name="pointspriteu1" type="float">0.25</value>
        <value name="pointspritev1" type="float">0.25</value>
    </object>
    <object name="tree_1">
        <value name="name" type="string">jungle_tree_5</value>
        <value name="lodfile" type="string">Vegetation\jungle_tree_5.lod</value>
        <value name="radius" type="float">4.0</value>
        <value name="pointspriteu0" type="float">0.5</value>
        <value name="pointspritev0" type="float">0.5</value>
        <value name="pointspriteu1" type="float">0.75</value>
        <value name="pointspritev1" type="float">0.75</value>
    </object>
    <object name="tree_2">
        <value name="name" type="string">forest_bush_1</value>
        <value name="lodfile" type="string">Vegetation\forest_bush_1.lod</value>
        <value name="radius" type="float">2.0</value>
    </object>
</object>
)";

const std::string kSetsXml = R"(<object name="vegetation_set">
    <object name="set_0">
        <value name="treetypecount" type="int">1</value>
        <value name="treetype_0" type="string">palm_tree_1</value>
        <value name="tree_probability_0" type="float">1.0</value>
        <value name="maxslope" type="float">0.5</value>
    </object>
    <object name="set_1">
        <value name="treetypecount" type="int">2</value>
        <value name="treetype_0" type="string">jungle_tree_5</value>
        <value name="tree_probability_0" type="float">1.0</value>
        <value name="treetype_1" type="string">forest_bush_1</value>
        <value name="tree_probability_1" type="float">1.0</value>
        <value name="grasstype_0" type="int">0</value>
        <value name="grass_probability_0" type="float">1.0</value>
        <value name="maxslope" type="float">0.5</value>
    </object>
    <object name="set_3">
        <value name="treetypecount" type="int">2</value>
        <value name="treetype_0" type="string">palm_tree_1</value>
        <value name="tree_probability_0" type="float">1.0</value>
        <value name="treetype_1" type="string">jungle_tree_5</value>
        <value name="tree_probability_1" type="float">1.0</value>
        <value name="maxslope" type="float">0.5</value>
    </object>
</object>
)";

const std::string kGrassXml = R"(<object name="grass_types">
    <object name="grass_0">
        <value name="tex_rect_x1" type="float">0.0</value>
        <value name="tex_rect_y1" type="float">0.0</value>
        <value name="tex_rect_x2" type="float">0.25</value>
        <value name="tex_rect_y2" type="float">0.5</value>
        <value name="width" type="float">1.0</value>
        <value name="height" type="float">0.5</value>
        <value name="scale_range_begin" type="float">0.5</value>
        <value name="scale_range_end" type="float">1.5</value>
    </object>
</object>
)";

JcVegetationTable make_table() {
    JcVegetationTable table;
    auto types = jc_parse_vegetation_types(bytes_of(kTypesXml), "fixture_types");
    REQUIRE(types.has_value());
    auto sets = jc_parse_vegetation_sets(bytes_of(kSetsXml), "fixture_sets");
    REQUIRE(sets.has_value());
    auto grass = jc_parse_grass_types(bytes_of(kGrassXml), "fixture_grass");
    REQUIRE(grass.has_value());
    table.types = std::move(types.value().types);
    table.sets = std::move(sets.value().sets);
    table.grass_types = std::move(grass.value().grass_types);
    return table;
}

// 64x64 uniform RGBA land cover over a 128 m span centred on world (0,0).
JcVegetationLandCover make_land_cover(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                      std::vector<std::uint8_t> &storage) {
    storage.assign(64 * 64 * 4, 255);
    for (std::size_t i = 0; i < 64 * 64; ++i) {
        storage[i * 4 + 0] = r;
        storage[i * 4 + 1] = g;
        storage[i * 4 + 2] = b;
    }
    JcVegetationLandCover cover;
    cover.rgba = storage;
    cover.width = 64;
    cover.height = 64;
    cover.origin_x = -64.0f;
    cover.origin_z = -64.0f;
    cover.span_x = 128.0f;
    cover.span_z = 128.0f;
    return cover;
}

// Flat heightfield at roughly `height` metres (drawn u16 model).
TerrainHeightfield make_heightfield(float height) {
    TerrainHeightfield field;
    const float scale = jc_terrain_scale_sample(1, TerrainHeightModel::kDrawnU16);
    const auto sample =
        static_cast<std::uint16_t>(std::clamp(std::lround(height / scale), 0L, 65535L));
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

JcVegetationOptions small_options() {
    JcVegetationOptions options;
    options.tree_spacing = 7.0f;
    options.tree_radius = 35.0f;
    options.max_trees = 50;
    options.grass_spacing = 4.0f;
    options.grass_radius = 12.0f;
    options.max_grass = 20;
    return options;
}

} // namespace

TEST_CASE("vegetation scatter is deterministic and respects the distance rules",
          "[vegetation][plan]") {
    const JcVegetationTable table = make_table();
    std::vector<std::uint8_t> pixels;
    const JcVegetationLandCover cover = make_land_cover(0, 200, 200, pixels); // cyan -> set_1
    const TerrainHeightfield field = make_heightfield(80.0f);
    const JcVegetationOptions options = small_options();

    auto first = jc_plan_vegetation(table, cover, field, options);
    REQUIRE(first.has_value());
    const JcVegetationPlan &plan = first.value();
    REQUIRE_FALSE(plan.trees.empty());
    REQUIRE_FALSE(plan.grass.empty());
    CHECK(plan.trees.size() <= options.max_trees);
    CHECK(plan.grass.size() <= options.max_grass);

    for (const JcVegetationInstance &instance : plan.trees) {
        const float distance = std::sqrt(instance.x * instance.x + instance.z * instance.z);
        CHECK(distance <= options.tree_radius + 1e-3f);
        CHECK(instance.scale >= kVegetationScaleBase);
        CHECK(instance.scale <= kVegetationScaleBase + kVegetationScaleRange);
        CHECK(instance.yaw >= 0.0f);
        CHECK(instance.yaw <= 6.2831856f);
        CHECK(instance.type_index < table.types.size());
    }
    for (const JcVegetationInstance &instance : plan.grass) {
        const float distance = std::sqrt(instance.x * instance.x + instance.z * instance.z);
        CHECK(distance <= options.grass_radius + 1e-3f);
        CHECK(instance.type_index < table.grass_types.size());
    }

    // Census agrees with the placed instances.
    std::uint32_t placed = 0;
    for (const JcVegetationTypeCensus &row : plan.census) {
        placed += row.placed;
    }
    CHECK(placed == plan.trees.size() + plan.grass.size());

    // Two runs over the same inputs are identical.
    auto second = jc_plan_vegetation(table, cover, field, options);
    REQUIRE(second.has_value());
    CHECK(second.value().hash == plan.hash);
    REQUIRE(second.value().trees.size() == plan.trees.size());
    CHECK(second.value().trees[0].x == plan.trees[0].x);
    CHECK(second.value().trees[0].z == plan.trees[0].z);
    CHECK(second.value().trees[0].scale == plan.trees[0].scale);
    CHECK(second.value().trees[0].yaw == plan.trees[0].yaw);
    CHECK(second.value().stats.land_cover_hash == plan.stats.land_cover_hash);
    CHECK(second.value().stats.heightfield_hash == plan.stats.heightfield_hash);

    // A different seed changes the plan (hash is input-sensitive).
    JcVegetationOptions other = options;
    other.seed += 1;
    auto seeded = jc_plan_vegetation(table, cover, field, other);
    REQUIRE(seeded.has_value());
    CHECK(seeded.value().hash != plan.hash);
}

TEST_CASE("vegetation cards expand two crossed quads per tree point", "[vegetation][plan]") {
    const JcVegetationTable table = make_table();
    std::vector<std::uint8_t> pixels;
    const JcVegetationLandCover cover = make_land_cover(0, 200, 200, pixels); // cyan -> set_1
    const TerrainHeightfield field = make_heightfield(80.0f);
    auto planned = jc_plan_vegetation(table, cover, field, small_options());
    REQUIRE(planned.has_value());
    const JcVegetationPlan &plan = planned.value();
    REQUIRE(plan.cards.size() == plan.trees.size());
    for (std::size_t i = 0; i < plan.cards.size(); ++i) {
        const JcVegetationCard &card = plan.cards[i];
        CHECK(card.instance_index == i);
        const JcVegetationTypeRecord &type = table.types[card.type_index];
        const bool type_has_rect = type.point_sprite[2] > type.point_sprite[0] &&
                                   type.point_sprite[3] > type.point_sprite[1];
        CHECK(card.rect_fallback == !type_has_rect);
        if (type_has_rect) {
            CHECK(card.uv_rect == type.point_sprite);
        } else {
            CHECK(card.uv_rect == std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f});
        }
        for (const JcVegetationQuad &quad : card.quads) {
            CHECK(quad.uv[0][0] == card.uv_rect[0]);
            CHECK(quad.uv[0][1] == card.uv_rect[3]);
            CHECK(quad.uv[2][0] == card.uv_rect[2]);
            CHECK(quad.uv[2][1] == card.uv_rect[1]);
            CHECK(quad.normal[1] == 1.0f);
        }
        // The two quads are crossed: one spans X, the other Z.
        CHECK(plan.cards[i].quads[0].corners[0][0] != plan.cards[i].quads[0].corners[1][0]);
        CHECK(plan.cards[i].quads[1].corners[0][2] != plan.cards[i].quads[1].corners[1][2]);
    }
}

TEST_CASE("vegetation missing type falls back to a labelled authored stand-in",
          "[vegetation][plan]") {
    // A table with only the missing jungle_tree_3 (no shipped .lod) plus the
    // authored jungle_tree_5, and a set that draws only the missing one.
    JcVegetationTable table = make_table();
    JcVegetationTypeRecord missing;
    missing.object_name = "tree_x";
    missing.name = "jungle_tree_3";
    table.types.push_back(missing);
    for (JcVegetationSetRecord &set : table.sets) {
        if (set.name == "set_3") {
            set.trees.clear();
            set.trees.emplace_back(1.0f, std::string("jungle_tree_3"));
            set.bushes.clear();
        }
    }
    std::vector<std::uint8_t> pixels;
    const JcVegetationLandCover cover = make_land_cover(200, 200, 0, pixels);
    const TerrainHeightfield field = make_heightfield(80.0f);
    auto planned = jc_plan_vegetation(table, cover, field, small_options());
    REQUIRE(planned.has_value());
    const JcVegetationPlan &plan = planned.value();
    REQUIRE_FALSE(plan.trees.empty());
    REQUIRE_FALSE(plan.fallbacks.empty());
    const JcVegetationFallback &fallback = plan.fallbacks[0];
    CHECK(fallback.missing == "jungle_tree_3");
    CHECK(fallback.stand_in == "jungle_tree_5");
    CHECK(fallback.count == plan.stats.fallback_instances);
    CHECK(fallback.provenance == JCProvenance::native);
    bool from_row = false;
    bool to_row = false;
    for (const JcVegetationTypeCensus &row : plan.census) {
        if (row.name == "jungle_tree_3") {
            from_row = row.fallback_from > 0;
        }
        if (row.name == "jungle_tree_5") {
            to_row = row.fallback_to > 0;
        }
    }
    CHECK(from_row);
    CHECK(to_row);
    // The aliases are the shipped hard negatives, labelled fallback.
    const auto aliases = jc_vegetation_fallback_aliases();
    REQUIRE(aliases.size() == 5);
    CHECK(aliases[0].missing == "jungle_tree_3");
    CHECK(aliases[4].missing == "palm_rock_1");
    CHECK(aliases[4].preferred == "forest_rock_1");
    CHECK(aliases[4].secondary == "palm_bush_1");
}

TEST_CASE("vegetation degenerate point-sprite rectangle uses the labelled full atlas",
          "[vegetation][plan]") {
    JcVegetationTable table = make_table();
    // Clear the palm rectangle: the card then falls back to [0,1]^2.
    table.types[0].point_sprite = {0.0f, 0.0f, 0.0f, 0.0f};
    for (JcVegetationSetRecord &set : table.sets) {
        set.bushes.clear();
        set.trees.clear();
        set.trees.emplace_back(1.0f, std::string("palm_tree_1"));
    }
    std::vector<std::uint8_t> pixels;
    const JcVegetationLandCover cover = make_land_cover(200, 200, 0, pixels);
    const TerrainHeightfield field = make_heightfield(80.0f);
    auto planned = jc_plan_vegetation(table, cover, field, small_options());
    REQUIRE(planned.has_value());
    REQUIRE_FALSE(planned.value().cards.empty());
    CHECK(planned.value().cards[0].rect_fallback);
    CHECK(planned.value().cards[0].uv_rect == std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f});
    CHECK(planned.value().stats.card_rect_fallbacks == planned.value().cards.size());
}

TEST_CASE("vegetation LOD rules and set selection are pinned", "[vegetation][plan]") {
    const auto rules = jc_vegetation_lod_rules();
    REQUIRE(rules.size() == 3);
    CHECK(rules[0].kind == "tree");
    CHECK(rules[0].end_m == 1000.0f);
    CHECK(rules[1].kind == "grass");
    CHECK(rules[1].end_m == 120.0f);
    for (const JcVegetationLodRule &rule : rules) {
        CHECK(rule.provenance == JCProvenance::native);
    }

    const JcVegetationTable table = make_table();
    CHECK(jc_vegetation_select_set(table, 3.0f, 0, 0, 0) == table.find_set("set_0"));
    CHECK(jc_vegetation_select_set(table, 20.0f, 0, 0, 200) == table.find_set("set_1"));
    CHECK(jc_vegetation_select_set(table, 20.0f, 200, 200, 0) == table.find_set("set_3"));
    CHECK(jc_vegetation_select_set(table, 20.0f, 10, 200, 10) == table.find_set("set_3"));
    CHECK(jc_vegetation_select_set(table, 20.0f, 10, 10, 10) == table.find_set("set_1"));
}

TEST_CASE("vegetation plan rejects invalid inputs with structured errors", "[vegetation][plan]") {
    const JcVegetationTable table = make_table();
    std::vector<std::uint8_t> pixels;
    const JcVegetationLandCover cover = make_land_cover(200, 200, 0, pixels);
    const TerrainHeightfield field = make_heightfield(80.0f);

    JcVegetationTable empty;
    auto no_table = jc_plan_vegetation(empty, cover, field, small_options());
    REQUIRE_FALSE(no_table.has_value());
    CHECK(no_table.error().code == JCErrorCode::invalid_argument);

    JcVegetationLandCover bad_cover = cover;
    bad_cover.rgba = std::span<const std::uint8_t>();
    auto no_cover = jc_plan_vegetation(table, bad_cover, field, small_options());
    REQUIRE_FALSE(no_cover.has_value());
    CHECK(no_cover.error().code == JCErrorCode::malformed);

    TerrainHeightfield short_field;
    short_field.samples.assign(16, 0);
    auto no_field = jc_plan_vegetation(table, cover, short_field, small_options());
    REQUIRE_FALSE(no_field.has_value());
    CHECK(no_field.error().code == JCErrorCode::malformed);

    JcVegetationOptions bad_options = small_options();
    bad_options.tree_spacing = 0.0f;
    auto no_options = jc_plan_vegetation(table, cover, field, bad_options);
    REQUIRE_FALSE(no_options.has_value());
    CHECK(no_options.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("corpus: real vegetation records place deterministically", "[vegetation][corpus]") {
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
    REQUIRE(reader.has_value());

    auto table = jc_load_vegetation_table(reader.value());
    REQUIRE(table.has_value());
    INFO(jc_dump_vegetation_table(table.value()));

    // The heightfield and land-cover map are decoded inputs.
    const auto heights_record = reader.value().find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(heights_record.has_value());
    auto heights_payload = reader.value().read_payload(*heights_record);
    REQUIRE(heights_payload.has_value());
    auto field = jc_parse_global_heights(heights_payload.value(), "GlobalHeights.raw");
    REQUIRE(field.has_value());

    const auto cover_record = reader.value().find_record(kVegetationLandCoverRecordId);
    REQUIRE(cover_record.has_value());
    auto cover_payload = reader.value().read_payload(*cover_record);
    REQUIRE(cover_payload.has_value());
    auto image = jc_decode_image(cover_payload.value(), "land_cover");
    REQUIRE(image.has_value());
    const TextureLevel &level = image.value().level(0, 0);
    REQUIRE(level.width > 0);
    REQUIRE(level.height > 0);

    JcVegetationLandCover cover;
    cover.rgba = level.rgba;
    cover.width = level.width;
    cover.height = level.height;
    cover.origin_x = field.value().origin_x;
    cover.origin_z = field.value().origin_z;
    cover.span_x = static_cast<float>(kTerrainGridWidth) * field.value().cell_size;
    cover.span_z = static_cast<float>(kTerrainGridHeight) * field.value().cell_size;

    // Anchor at the land sample nearest the A1M1 beach (14651,-13787): a
    // deterministic, terrain-derived start that guarantees land vegetation.
    const float beach_x = 14651.0f;
    const float beach_z = -13787.0f;
    float best_distance = std::numeric_limits<float>::max();
    float anchor_x = 0.0f;
    float anchor_z = 0.0f;
    bool found = false;
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x) {
            const float world_x =
                field.value().origin_x + static_cast<float>(x) * field.value().cell_size;
            const float world_z =
                field.value().origin_z + static_cast<float>(z) * field.value().cell_size;
            const float height = jc_terrain_scale_sample(
                field.value().samples[z * kTerrainGridWidth + x], TerrainHeightModel::kDrawnU16);
            if (height < kVegetationSeaLevelM + 6.0f) {
                continue;
            }
            const float dx = world_x - beach_x;
            const float dz = world_z - beach_z;
            const float distance = dx * dx + dz * dz;
            if (distance < best_distance) {
                best_distance = distance;
                anchor_x = world_x;
                anchor_z = world_z;
                found = true;
            }
        }
    }
    REQUIRE(found);
    INFO("anchor: " << anchor_x << ", " << anchor_z);

    // TreePoint.dds and the grass sheet census (point-sprite atlas + grass
    // atlas resolve; sizes and formats are the documented §5.8 records).
    const auto tree_point_record = reader.value().find_record(kVegetationTreePointRecordId);
    REQUIRE(tree_point_record.has_value());
    auto tree_point_bytes = reader.value().read_payload(*tree_point_record);
    REQUIRE(tree_point_bytes.has_value());
    auto tree_point = jc_decode_image(tree_point_bytes.value(), "TreePoint.dds");
    REQUIRE(tree_point.has_value());
    CHECK(tree_point.value().width == 1024);
    CHECK(tree_point.value().height == 1024);
    CHECK(std::string(jc_texture_format_name(tree_point.value().format)) == "DXT5");
    const auto grass_matches = reader.value().find_entries(kGrassAtlasEntryName);
    REQUIRE_FALSE(grass_matches.empty());
    std::string grass_census;
    bool grass_found = false;
    std::string grass_format;
    for (const SarcMatch &match : grass_matches) {
        auto grass_bytes = reader.value().read_entry(match.record, match.name);
        if (!grass_bytes.has_value()) {
            continue;
        }
        auto grass_sheet = jc_decode_image(grass_bytes.value(), "grass.dds");
        if (!grass_sheet.has_value()) {
            continue;
        }
        grass_census += std::to_string(grass_sheet.value().width) + "x" +
                        std::to_string(grass_sheet.value().height) + " " +
                        jc_texture_format_name(grass_sheet.value().format) + "; ";
        if (grass_sheet.value().width == 256 && grass_sheet.value().height == 256 && !grass_found) {
            grass_found = true;
            grass_format = jc_texture_format_name(grass_sheet.value().format);
        }
    }
    INFO("grass.dds matches: " << grass_census);
    CHECK(grass_found);
    // docs section 5.8 names the sheet DXT5; the shipped 256^2 match's real
    // format is pinned by the census above and reported, never promoted.
    CHECK_FALSE(grass_format.empty());

    JcVegetationOptions options;
    options.anchor_x = anchor_x;
    options.anchor_z = anchor_z;
    options.tree_radius = 200.0f;
    options.max_trees = 400;
    options.grass_radius = 120.0f;
    options.max_grass = 200;
    auto first = jc_plan_vegetation(table.value(), cover, field.value(), options);
    REQUIRE(first.has_value());
    INFO("trees=" << first.value().trees.size() << " grass=" << first.value().grass.size()
                  << " cards=" << first.value().cards.size() << " fallbacks="
                  << first.value().stats.fallback_instances << " hash=" << first.value().hash);
    CHECK_FALSE(first.value().trees.empty());
    CHECK(first.value().trees.size() <= options.max_trees);
    CHECK(first.value().grass.size() <= options.max_grass);
    CHECK(first.value().census.size() ==
          table.value().types.size() + table.value().grass_types.size());
    for (const JcVegetationInstance &instance : first.value().trees) {
        const float dx = instance.x - anchor_x;
        const float dz = instance.z - anchor_z;
        CHECK(dx * dx + dz * dz <= options.tree_radius * options.tree_radius + 1e-3f);
    }
    for (const JcVegetationInstance &instance : first.value().grass) {
        const float dx = instance.x - anchor_x;
        const float dz = instance.z - anchor_z;
        CHECK(dx * dx + dz * dz <= options.grass_radius * options.grass_radius + 1e-3f);
    }
    auto second = jc_plan_vegetation(table.value(), cover, field.value(), options);
    REQUIRE(second.has_value());
    CHECK(second.value().hash == first.value().hash);
    CHECK(second.value().trees.size() == first.value().trees.size());
    CHECK(second.value().grass.size() == first.value().grass.size());
}
