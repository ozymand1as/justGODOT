// Vegetation table reader tests (docs/playability-plan.md W2.6;
// docs/decoding-reference.md section 5.8): the XML subset scanner, typed
// records, property retention/states, structured malformed errors, the
// canonical hash determinism and the opt-in corpus census (30 types / 7 sets /
// 10 grass types) that self-skips without JC_GAME_ROOT.
//
// Synthetic fixtures only: no original asset bytes.

#include "archive/archive_reader.hpp"
#include "assets/vegetation_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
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

const std::string kTypesXml = R"(<?xml version="1.0"?>
<!-- shipped-shape fixture -->
<object name="vegetation_types">
    <object name="tree_0">
        <value name="name" type="string">palm_tree_1</value>
        <value name="lodfile" type="string">Vegetation\palm_tree_1.lod</value>
        <value name="radius" type="float">3.5</value>
        <value name="bushcount" type="int">2</value>
        <value name="has_collision" type="int">1</value>
        <value name="pointspriteu0" type="float">0.25</value>
        <value name="pointspritev0" type="float">0.5</value>
        <value name="pointspriteu1" type="float">0.5</value>
        <value name="pointspritev1" type="float">0.75</value>
        <value name="mystery" type="int">7</value>
        <value name="name" type="string">duplicate_name</value>
    </object>
    <object name="tree_1">
        <value name="name" type="string">jungle_tree_5</value>
        <value name="lodfile" type="string">Vegetation\jungle_tree_5.lod</value>
        <value name="radius" type="float">not-a-number</value>
    </object>
</object>
)";

const std::string kSetsXml = R"(<object name="vegetation_set">
    <object name="set_0">
        <value name="treetypecount" type="int">2</value>
        <value name="treetype_0" type="string">palm_tree_1</value>
        <value name="tree_probability_0" type="float">0.5</value>
        <value name="treetype_1" type="string">palm_bush_1</value>
        <value name="tree_probability_1" type="float">0.25</value>
        <value name="bushtypecount" type="int">0</value>
        <value name="grasstype_0" type="int">3</value>
        <value name="grass_probability_0" type="float">0.75</value>
        <value name="maxslope" type="float">0.7</value>
        <value name="minheight" type="float">2.0</value>
        <value name="far_tree_layer" type="int">1</value>
    </object>
</object>
)";

const std::string kGrassXml = R"(<object name="grass_types">
    <object name="grass_0">
        <value name="tex_rect_x1" type="float">0.0</value>
        <value name="tex_rect_y1" type="float">0.0</value>
        <value name="tex_rect_x2" type="float">0.25</value>
        <value name="tex_rect_y2" type="float">0.5</value>
        <value name="width" type="float">1.5</value>
        <value name="height" type="float">0.8</value>
        <value name="scale_range_begin" type="float">0.5</value>
        <value name="scale_range_end" type="float">1.5</value>
        <value name="spread_factor" type="float">0.3</value>
        <value name="sway_factor" type="float">0.1</value>
    </object>
</object>
)";

} // namespace

TEST_CASE("vegetation types XML parses into typed records with property retention",
          "[vegetation][reader]") {
    auto parsed = jc_parse_vegetation_types(bytes_of(kTypesXml), "fixture_types");
    REQUIRE(parsed.has_value());
    const JcVegetationTable &table = parsed.value();
    REQUIRE(table.types.size() == 2);

    const JcVegetationTypeRecord &palm = table.types[0];
    CHECK(palm.object_name == "tree_0");
    CHECK(palm.name == "palm_tree_1");
    CHECK(palm.lod == "Vegetation\\palm_tree_1.lod");
    CHECK(palm.radius == 3.5f);
    CHECK(palm.bushcount == 2);
    CHECK(palm.has_collision);
    CHECK(palm.point_sprite[0] == 0.25f);
    CHECK(palm.point_sprite[1] == 0.5f);
    CHECK(palm.point_sprite[2] == 0.5f);
    CHECK(palm.point_sprite[3] == 0.75f);
    // Every authored property is retained, in document order.
    REQUIRE(palm.properties.size() == 11);
    CHECK(palm.properties[0].name == "name");
    CHECK(palm.properties[0].state == JcVegetationPropertyState::decoded);
    CHECK(palm.properties[9].name == "mystery");
    CHECK(palm.properties[9].state == JcVegetationPropertyState::unknown);
    CHECK(palm.properties[10].name == "name");
    CHECK(palm.properties[10].state == JcVegetationPropertyState::duplicate);
    CHECK(palm.has("radius"));
    CHECK(palm.find("radius") != nullptr);
    CHECK(palm.find("absent") == nullptr);

    // A known column with non-numeric text is retained as invalid, and the
    // typed member keeps the loader default (never silently authored).
    const JcVegetationTypeRecord &jungle = table.types[1];
    CHECK(jungle.radius == 1.0f);
    CHECK(jungle.find("radius")->state == JcVegetationPropertyState::invalid);

    CHECK(table.property_count == 14);
    CHECK(table.unknown_property_count == 1);
    CHECK(table.invalid_property_count == 1);

    // Determinism: the same bytes parse to the same canonical hash.
    auto again = jc_parse_vegetation_types(bytes_of(kTypesXml), "fixture_types");
    REQUIRE(again.has_value());
    CHECK(again.value().canonical_hash() == table.canonical_hash());
    // A byte change moves the hash.
    std::string changed = kTypesXml;
    const std::size_t where = changed.find("3.5");
    REQUIRE(where != std::string::npos);
    changed.replace(where, 3, "4.5");
    auto changed_parse = jc_parse_vegetation_types(bytes_of(changed), "fixture_types");
    REQUIRE(changed_parse.has_value());
    CHECK(changed_parse.value().canonical_hash() != table.canonical_hash());
}

TEST_CASE("vegetation types malformed documents return structured errors", "[vegetation][reader]") {
    auto expect_malformed = [](const std::string &document) {
        auto parsed = jc_parse_vegetation_types(bytes_of(document), "bad_types");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().source == "bad_types");
        CHECK_FALSE(parsed.error().reason.empty());
    };
    expect_malformed("");                                          // empty
    expect_malformed("<object name=\"vegetation_set\"></object>"); // wrong root
    expect_malformed("<object name=\"vegetation_types\"><!-- open</object>");
    expect_malformed("<object name=\"vegetation_types\"><object name=\"tree_0\">"
                     "<value name=\"name\" type=\"string\">x</value></object></object>");
    expect_malformed("<object name=\"vegetation_types\"><object name=\"tree_0\"><object "
                     "name=\"tree_1\"></object></object></object>");
    expect_malformed("<object name=\"vegetation_types\"><value name=\"name\" "
                     "type=\"string\">x</value></object>");
    expect_malformed("<object name=\"vegetation_types\"><object name=\"tree_0\">"
                     "<value name=\"name\" type=\"string\">x</value>");
}

TEST_CASE("vegetation set XML parses weighted rows and rejects short row lists",
          "[vegetation][reader]") {
    auto parsed = jc_parse_vegetation_sets(bytes_of(kSetsXml), "fixture_sets");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().sets.size() == 1);
    const JcVegetationSetRecord &set = parsed.value().sets[0];
    CHECK(set.name == "set_0");
    REQUIRE(set.trees.size() == 2);
    CHECK(set.trees[0].first == 0.5f);
    CHECK(set.trees[0].second == "palm_tree_1");
    CHECK(set.trees[1].first == 0.25f);
    CHECK(set.trees[1].second == "palm_bush_1");
    CHECK(set.bushes.empty());
    REQUIRE(set.grasses.size() == 1);
    CHECK(set.grasses[0].first == 0.75f);
    CHECK(set.grasses[0].second == 3);
    CHECK(set.max_slope == 0.7f);
    CHECK(set.min_height == 2.0f);
    CHECK(set.far_tree_layer == 1);

    std::string short_rows = kSetsXml;
    const std::size_t count = short_rows.find(">2</value>");
    REQUIRE(count != std::string::npos);
    short_rows.replace(count, 10, ">3</value>");
    auto failed = jc_parse_vegetation_sets(bytes_of(short_rows), "bad_sets");
    REQUIRE_FALSE(failed.has_value());
    INFO(failed.error().format());
    CHECK(failed.error().code == JCErrorCode::malformed);
    CHECK(failed.error().reason.find("treetype") != std::string::npos);
}

TEST_CASE("grass types XML parses the atlas rectangle and validates it", "[vegetation][reader]") {
    auto parsed = jc_parse_grass_types(bytes_of(kGrassXml), "fixture_grass");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().grass_types.size() == 1);
    const JcGrassTypeRecord &grass = parsed.value().grass_types[0];
    CHECK(grass.object_name == "grass_0");
    CHECK(grass.rect[0] == 0.0f);
    CHECK(grass.rect[2] == 0.25f);
    CHECK(grass.rect[3] == 0.5f);
    CHECK(grass.width == 1.5f);
    CHECK(grass.height == 0.8f);
    CHECK(grass.scale_begin == 0.5f);
    CHECK(grass.scale_end == 1.5f);
    CHECK(grass.spread == 0.3f);
    CHECK(grass.sway == 0.1f);

    std::string inverted = kGrassXml;
    const std::size_t rect = inverted.find(">0.25</value>");
    REQUIRE(rect != std::string::npos);
    inverted.replace(rect, 4, ">-1");
    auto failed = jc_parse_grass_types(bytes_of(inverted), "bad_grass");
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code == JCErrorCode::malformed);
}

TEST_CASE("corpus: vegetation tables load by record id and hash deterministically",
          "[vegetation][corpus]") {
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
    auto first = jc_load_vegetation_table(reader.value());
    std::string load_detail;
    if (!first.has_value()) {
        load_detail = first.error().format();
    }
    INFO(load_detail);
    REQUIRE(first.has_value());
    INFO(jc_dump_vegetation_table(first.value()));
    CHECK(first.value().types.size() == 30);
    CHECK(first.value().sets.size() == 7);
    CHECK(first.value().grass_types.size() == 10);
    CHECK(first.value().types_record == kVegetationTypesRecordId);
    CHECK(first.value().sets_record == kVegetationSetRecordId);
    CHECK(first.value().grass_record == kGrassTypesRecordId);
    // Every type row names a shipped lodfile stem (the hard-negative check is
    // a mesh-resolution question, not a table question).
    for (const JcVegetationTypeRecord &type : first.value().types) {
        CHECK_FALSE(type.name.empty());
        CHECK_FALSE(type.lod.empty());
    }
    auto second = jc_load_vegetation_table(reader.value());
    REQUIRE(second.has_value());
    CHECK(second.value().canonical_hash() == first.value().canonical_hash());
}
