// Mission -> world mapping tests (playability plan W1.2 + W1.4b): the derived
// cover-blo-instances rule, the terrain rect, the mission-scoped attach table
// and the sibling-.cgd fallback, over synthetic in-memory MissionDefinitions
// and synthetic .blo byte fixtures only — CI-safe without the original
// installation. The optional full-corpus check (A1M1 -> st_sea_puertoprimobeach.blo,
// matched_positions=31, distance=1.276 from jcause/out/step16/a31/run.log) is
// an opt-in TEST_CASE at the bottom that skips itself when JC_GAME_ROOT is
// unset. Fixture layouts follow docs/decoding-reference.md section 2.5 (the
// .blo records) and the Raw Property tables of section 1.3 (the mission roots).
#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_world_map.hpp"
#include <algorithm>
#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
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

// String form 2: 01 03 00 <u16 len> <text> (the "inst" terminator spelling).
void put_string_form2(Bytes &out, std::string_view text) {
    put_u8(out, 0x01);
    put_u8(out, 0x03);
    put_u8(out, 0x00);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// String form 1: 03 <u16 len> <text> (the .lod/.pfx reference spelling).
void put_string_form1(Bytes &out, std::string_view text) {
    put_u8(out, 0x03);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// A top-level .blo record: tag + instance_id + node tag + flags + transform
// (marker + identity basis + translation) + property. When this is the first
// thing written, its first nine bytes double as the file header, matching
// shipped files (same spelling as tests/cpp/test_blo_reader.cpp).
void put_top_level(Bytes &out, std::uint32_t instance_id, float x, float z,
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
    put_u16(out, 0); // flags
    // The 5-byte transform marker (Matrix4x3 id 0x0acaeff1 + variant type 8).
    put_u8(out, 0xb1);
    put_u8(out, 0xef);
    put_u8(out, 0xca);
    put_u8(out, 0x0a);
    put_u8(out, 0x08);
    const std::array<float, 9> identity = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (float value : identity)
        put_f32(out, value);
    put_f32(out, x);
    put_f32(out, 0.0f);
    put_f32(out, z);
    put_raw(out, property);
}

// A scene container: one top-level record per (x, z) point. `lod` adds a
// .lod string reference to every record's property (the sibling-.cgd
// fallback decision keys on it); without it the records carry only the
// terminator (no .lod reference, like the reference's sound/particle
// containers).
Bytes make_scene_blo(std::span<const std::pair<float, float>> points, std::string_view lod) {
    Bytes file;
    std::uint32_t instance_id = 1000;
    for (const auto &[x, z] : points) {
        Bytes property;
        if (!lod.empty())
            put_string_form1(property, lod);
        put_string_form2(property, "inst");
        put_top_level(file, instance_id++, x, z, property);
    }
    return file;
}

// Braced-list convenience for fixtures.
Bytes make_scene_blo(std::initializer_list<std::pair<float, float>> points, std::string_view lod) {
    return make_scene_blo(std::span<const std::pair<float, float>>(points.begin(), points.size()),
                          lod);
}

// --- synthetic mission definitions -------------------------------------------

MissionTransform transform_at(float x, float z) {
    MissionTransform transform;
    transform.values[9] = x;
    transform.values[10] = 0.0f;
    transform.values[11] = z;
    transform.position = MissionVec3{x, 0.0f, z};
    return transform;
}

// A Raw Property root carrying the intact .lod reference (0xea402acf, byte
// string) — the weapon-detection field the reference reads for
// CSimpleRigidObject/CDamageableObject roots.
RawPropertyNode weapon_root(std::string_view lod) {
    RawPropertyNode node;
    RawPropertySection section;
    section.type = RawPropertySectionType::HashedVariants;
    section.element_count = 1;
    RawPropertyHashedVariant variant;
    variant.id = 0xea402acfu;
    variant.variant.type = RawPropertyVariantType::Bytes;
    variant.variant.byte_data.assign(lod.begin(), lod.end());
    section.hashed_variants.push_back(std::move(variant));
    node.sections.push_back(std::move(section));
    return node;
}

MissionObject make_object(std::optional<std::string> class_name, std::size_t root_index) {
    MissionObject object;
    object.class_name = std::move(class_name);
    object.root_index = root_index;
    return object;
}

// A CObjective fixture with the string key the reference requires before it
// reads the marker: an unkeyed objective root is skipped entirely
// (mission_catalog.cpp `if (key == nullptr || key->text.empty()) continue;`).
void give_objective_key(MissionObject &object, std::string key = "fixture_objective") {
    MissionObjectiveFields fields;
    fields.objective_key = std::move(key);
    object.objective = std::move(fields);
}

// --- local text helpers (mirror the module's private rules for fixtures) ----
std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string path_base(std::string_view path) {
    const auto slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size())
        return false;
    return lower_ascii(text.substr(text.size() - suffix.size())) == lower_ascii(suffix);
}

std::vector<std::pair<float, float>> positions_as_pairs(const std::vector<MissionVec3> &positions) {
    std::vector<std::pair<float, float>> pairs;
    pairs.reserve(positions.size());
    for (const MissionVec3 &position : positions)
        pairs.emplace_back(position.x, position.z);
    return pairs;
}

} // namespace

TEST_CASE("world map: collects positions in fixed order and drops unusable") {
    MissionDefinition mission;
    // Objectives: a usable marker, the shipped (0,0,0) placeholder and a
    // marker-less objective.
    {
        MissionObject object = make_object("CObjective", mission.roots.size());
        give_objective_key(object);
        object.marker = MissionVec3{100.0f, 0.0f, 200.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        MissionObject object = make_object("CObjective", mission.roots.size());
        give_objective_key(object);
        object.marker = MissionVec3{0.0f, 0.0f, 0.0f}; // placeholder: dropped
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        MissionObject object = make_object("CObjective", mission.roots.size());
        give_objective_key(object);
        mission.objects.push_back(object); // no marker: dropped
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        // No string key: the reference skips the root before reading the
        // marker, so this usable marker is dropped too.
        MissionObject object = make_object("CObjective", mission.roots.size());
        object.marker = MissionVec3{500.0f, 0.0f, 600.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    // Trigger: volume centre = transform translation (values 9..11).
    {
        MissionObject object = make_object("CTrigger", mission.roots.size());
        object.transform = transform_at(50.0f, 60.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    // Vehicle + agent spawns.
    {
        MissionObject object = make_object("CVehicleSpawnPoint", mission.roots.size());
        object.transform = transform_at(10.0f, 20.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        MissionObject object = make_object("CAgentSpawnPoint", mission.roots.size());
        object.transform = transform_at(30.0f, 40.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        MissionObject object = make_object("CAgentSpawnPoint", mission.roots.size());
        object.transform = transform_at(0.0f, 2.0f); // |z| > 1: kept
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    // Weapon objects: rigid/damageable roots whose .lod names a weapon.
    {
        MissionObject object = make_object("CSimpleRigidObject", mission.roots.size());
        object.transform = transform_at(5.0f, 6.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(weapon_root("weapons\\weap_029.lod"));
    }
    {
        MissionObject object = make_object("CSimpleRigidObject", mission.roots.size());
        object.transform = transform_at(900.0f, 900.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(weapon_root("models\\foo.lod")); // not a weapon
    }
    {
        MissionObject object = make_object("CDamageableObject", mission.roots.size());
        object.transform = transform_at(70.0f, 80.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(weapon_root("weapons\\barrel.lod"));
    }
    // A dialog with a transform is not a world position; an untyped stub is
    // never collected.
    {
        MissionObject object = make_object("CDialog", mission.roots.size());
        object.transform = transform_at(120.0f, 130.0f);
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    {
        MissionObject object = make_object(std::nullopt, mission.roots.size());
        object.marker = MissionVec3{140.0f, 0.0f, 150.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }

    const std::vector<MissionVec3> positions = jc_collect_mission_positions(mission);
    // Fixed order: objectives, triggers, vehicles, agents, weapons.
    const std::vector<MissionVec3> expected{
        {100.0f, 0.0f, 200.0f}, {50.0f, 0.0f, 60.0f}, {10.0f, 0.0f, 20.0f}, {30.0f, 0.0f, 40.0f},
        {0.0f, 0.0f, 2.0f},     {5.0f, 0.0f, 6.0f},   {70.0f, 0.0f, 80.0f}};
    REQUIRE(positions.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        INFO("position " << i);
        REQUIRE(positions[i].x == expected[i].x);
        REQUIRE(positions[i].y == expected[i].y);
        REQUIRE(positions[i].z == expected[i].z);
    }
}

TEST_CASE("world map: terrain rect constants, clamping and empty input") {
    // The A1M1 reference rect (jcause/out/step16/a31/run.log):
    // rect=x443..487,z20..44 world=(12053.590,-14979.870)-(14694.787,-13651.964).
    const std::vector<MissionVec3> a1m1_corners{{12053.59f, 0.0f, -14979.87f},
                                                {14694.787f, 0.0f, -13651.964f}};
    const MissionTerrainRect rect = jc_mission_terrain_rect(a1m1_corners);
    REQUIRE(rect.valid);
    REQUIRE(rect.first_sample_x == 443);
    REQUIRE(rect.last_sample_x == 487);
    REQUIRE(rect.first_sample_z == 20);
    REQUIRE(rect.last_sample_z == 44);
    REQUIRE(rect.position_count == 2U);

    // Clamping to 0..511 inclusive on both axes.
    const std::vector<MissionVec3> extremes{{-20000.0f, 0.0f, 20000.0f},
                                            {20000.0f, 0.0f, -20000.0f}};
    const MissionTerrainRect clamped = jc_mission_terrain_rect(extremes);
    REQUIRE(clamped.valid);
    REQUIRE(clamped.first_sample_x == 0);
    REQUIRE(clamped.last_sample_x == 511);
    REQUIRE(clamped.first_sample_z == 0);
    REQUIRE(clamped.last_sample_z == 511);

    // Empty input: invalid rect (never fabricated).
    const MissionTerrainRect empty = jc_mission_terrain_rect({});
    REQUIRE_FALSE(empty.valid);

    // Order independence: the same set in any order yields the same rect.
    std::vector<MissionVec3> reversed(a1m1_corners.rbegin(), a1m1_corners.rend());
    const MissionTerrainRect flipped = jc_mission_terrain_rect(reversed);
    REQUIRE(flipped.first_sample_x == rect.first_sample_x);
    REQUIRE(flipped.last_sample_x == rect.last_sample_x);
    REQUIRE(flipped.first_sample_z == rect.first_sample_z);
    REQUIRE(flipped.last_sample_z == rect.last_sample_z);
}

TEST_CASE("world map: scene index dedupes basenames and counts skips") {
    Bytes first = make_scene_blo({{10.0f, 20.0f}, {30.0f, 40.0f}}, std::string());
    Bytes duplicate = make_scene_blo({{999.0f, 999.0f}}, std::string());
    const Bytes garbage = {'n', 'o', 't', ' ', 'a', ' ', 'b', 'l', 'o', '!', 'f',
                           'i', 'l', 'e', '!', '!', '!', '!', '!', '!', '!', '!'};
    const std::vector<MissionBloPayload> payloads{
        {"dup.blo", first},   {"DUP.blo", duplicate}, // case-insensitive duplicate: first wins
        {"notes.txt", first},                         // not a .blo: skipped
        {"empty.blo", {}},                            // zero bytes: skipped
        {"bad.blo", garbage},                         // malformed: skipped
    };
    const MissionSceneIndex index = jc_build_mission_scene_index(payloads);
    REQUIRE(index.indexed_containers == 1U);
    REQUIRE(index.skipped_containers == 3U);
    REQUIRE(index.points.size() == 2U);
    // The FIRST payload's points are indexed (reference dedupe parity).
    REQUIRE(index.points[0].x == 10.0f);
    REQUIRE(index.points[0].z == 20.0f);
    REQUIRE(index.points[1].x == 30.0f);
    REQUIRE(index.points[1].z == 40.0f);
    REQUIRE(index.points[0].base == "dup.blo");
    REQUIRE(index.points[0].instance_id == 1000U);
}

TEST_CASE("world map: scoring prefers coverage and excludes world containers") {
    // A1M1-like mapping: three markers covered by one scene container beat a
    // single prop container that happens to sit on one marker.
    const std::vector<MissionVec3> positions{
        {100.0f, 0.0f, 100.0f}, {200.0f, 0.0f, 100.0f}, {300.0f, 0.0f, 100.0f}};
    Bytes cover =
        make_scene_blo({{100.0f, 100.0f}, {200.0f, 100.0f}, {300.0f, 100.0f}}, std::string());
    Bytes near = make_scene_blo({{100.5f, 100.0f}}, std::string());
    // World containers (ws_/smt_province/test_ prefixes) sit exactly on the
    // markers but must never win (reference is_world_container).
    Bytes world1 = make_scene_blo(positions_as_pairs(positions), std::string());
    Bytes world2 = make_scene_blo(positions_as_pairs(positions), std::string());
    Bytes world3 = make_scene_blo(positions_as_pairs(positions), std::string());
    const std::vector<MissionBloPayload> payloads{{"cover.blo", cover},
                                                  {"near.blo", near},
                                                  {"ws_region.blo", world1},
                                                  {"smt_province_big.blo", world2},
                                                  {"test_area.blo", world3}};
    const MissionSceneIndex index = jc_build_mission_scene_index(payloads);
    const MissionSceneMatch match = jc_nearest_scene(index, positions);
    REQUIRE(match.resolved);
    REQUIRE(match.entry == "cover.blo");
    REQUIRE(match.source == "cover-blo-instances");
    REQUIRE(match.matched_positions == 3U);
    REQUIRE(match.distance == 0.0f);
    REQUIRE(match.instance_count == 3U);

    // Nearest tie-break: equal coverage, the closer container wins.
    Bytes far_solid =
        make_scene_blo({{110.0f, 100.0f}, {210.0f, 100.0f}, {310.0f, 100.0f}}, std::string());
    Bytes near_solid =
        make_scene_blo({{105.0f, 100.0f}, {205.0f, 100.0f}, {305.0f, 100.0f}}, std::string());
    const std::vector<MissionBloPayload> tie_payloads{{"z_far.blo", far_solid},
                                                      {"a_near.blo", near_solid}};
    const MissionSceneIndex tie_index = jc_build_mission_scene_index(tie_payloads);
    const MissionSceneMatch tie = jc_nearest_scene(tie_index, positions);
    REQUIRE(tie.resolved);
    REQUIRE(tie.entry == "a_near.blo"); // covers 3, nearest 5 m
    REQUIRE(tie.distance == 5.0f);

    // Name tie-break: equal coverage and distance, ascending base name.
    Bytes twin1 =
        make_scene_blo({{100.0f, 100.0f}, {200.0f, 100.0f}, {300.0f, 100.0f}}, std::string());
    Bytes twin2 =
        make_scene_blo({{100.0f, 100.0f}, {200.0f, 100.0f}, {300.0f, 100.0f}}, std::string());
    const std::vector<MissionBloPayload> name_payloads{{"zz.blo", twin1}, {"aa.blo", twin2}};
    const MissionSceneIndex name_index = jc_build_mission_scene_index(name_payloads);
    const MissionSceneMatch named = jc_nearest_scene(name_index, positions);
    REQUIRE(named.resolved);
    REQUIRE(named.entry == "aa.blo");
}

TEST_CASE("world map: min_cover rule (2 positions need 2 covered)") {
    const std::pair<float, float> near_point{100.0f, 100.0f};
    const Bytes one_cover = make_scene_blo({near_point}, std::string());

    // Two query positions, only one covered: below min_cover -> unresolved.
    const std::vector<MissionVec3> two_positions{{100.0f, 0.0f, 100.0f}, {5000.0f, 0.0f, 5000.0f}};
    const std::vector<MissionBloPayload> two_payloads{{"lonely.blo", one_cover}};
    const MissionSceneIndex two_index = jc_build_mission_scene_index(two_payloads);
    const MissionSceneMatch two = jc_nearest_scene(two_index, two_positions);
    REQUIRE_FALSE(two.resolved);
    REQUIRE(two.source == "unresolved");

    // Two query positions, both covered: resolved.
    const Bytes both_cover = make_scene_blo({{100.0f, 100.0f}, {5000.0f, 5000.0f}}, std::string());
    const std::vector<MissionBloPayload> both_payloads{{"pair.blo", both_cover}};
    const MissionSceneIndex both_index = jc_build_mission_scene_index(both_payloads);
    const MissionSceneMatch both = jc_nearest_scene(both_index, two_positions);
    REQUIRE(both.resolved);
    REQUIRE(both.matched_positions == 2U);

    // A single query position needs only one covered (min_cover = 1).
    const std::vector<MissionVec3> one_position{{100.0f, 0.0f, 100.0f}};
    const MissionSceneMatch single = jc_nearest_scene(two_index, one_position);
    REQUIRE(single.resolved);
    REQUIRE(single.entry == "lonely.blo");
    REQUIRE(single.matched_positions == 1U);

    // No usable positions: unresolved even with a perfect index.
    const std::vector<MissionVec3> unusable{{0.0f, 0.0f, 0.0f}, {0.5f, 0.0f, 0.5f}};
    const MissionSceneMatch none = jc_nearest_scene(two_index, unusable);
    REQUIRE_FALSE(none.resolved);

    // The optional fallback start is queried only when nothing survived.
    const MissionVec3 start{100.0f, 0.0f, 100.0f};
    const MissionSceneMatch started = jc_nearest_scene(two_index, unusable, &start);
    REQUIRE(started.resolved);
    REQUIRE(started.entry == "lonely.blo");

    // An empty index never resolves.
    const MissionSceneIndex empty_index;
    REQUIRE_FALSE(jc_nearest_scene(empty_index, one_position).resolved);
}

TEST_CASE("world map: unresolved mapping takes the labelled deterministic fallback") {
    MissionDefinition mission; // no objects: no usable positions
    const JCResult<MissionWorldMapReport> result = jc_map_mission_world("A9M99", mission, {});
    REQUIRE(result.has_value());
    const MissionWorldMapReport &report = result.value();
    REQUIRE_FALSE(report.match.resolved);
    REQUIRE(report.match.source == "unresolved");
    REQUIRE(report.scene == kMissionFallbackScene);
    REQUIRE(report.scene == "st_sea_puertoprimobeach.blo");
    REQUIRE(report.fallback);
    REQUIRE(report.note == kMissionFallbackNote);
    REQUIRE(report.note == "scene mapping unknown; this is not presented as the mission area");
    REQUIRE(report.query_positions == 0U);
    REQUIRE_FALSE(report.terrain.valid);

    const std::string text = jc_mission_world_map_report(report);
    REQUIRE(text == "mission.scene: scene=st_sea_puertoprimobeach.blo "
                    "source=deterministic-fallback fallback=1 "
                    "note=\"scene mapping unknown; this is not presented as the "
                    "mission area\"\n"
                    "mission.terrain: rect=none\n");
}

TEST_CASE("world map: attach table (W1.4b)") {
    const std::optional<MissionWorldAttach> a1m2 = jc_mission_attach_plan("A1M2");
    REQUIRE(a1m2.has_value());
    REQUIRE(a1m2->extra_world_specs ==
            std::vector<std::string>{"si_prisonfortress.blo", "si_prisonfortressentrance.blo"});
    REQUIRE(a1m2->include_cgd_placements);

    const std::optional<MissionWorldAttach> a3m15 = jc_mission_attach_plan("A3M15");
    REQUIRE(a3m15.has_value());
    REQUIRE(a3m15->extra_world_specs.empty());
    REQUIRE(a3m15->include_cgd_placements); // sibling .cgd only

    const std::optional<MissionWorldAttach> a3m20 = jc_mission_attach_plan("A3M20");
    REQUIRE(a3m20.has_value());
    REQUIRE(a3m20->extra_world_specs == std::vector<std::string>{"na_key_montalbanairport.blo"});
    REQUIRE(a3m20->include_cgd_placements);

    const std::optional<MissionWorldAttach> a2m16 = jc_mission_attach_plan("A2M16");
    REQUIRE(a2m16.has_value());
    REQUIRE(a2m16->extra_world_specs ==
            std::vector<std::string>{"se_lab_section.blo", "se_fuel_tanks.blo"});
    REQUIRE(a2m16->include_cgd_placements);

    const std::optional<MissionWorldAttach> a2m09 = jc_mission_attach_plan("A2M09");
    REQUIRE(a2m09.has_value());
    REQUIRE(a2m09->extra_world_specs.size() == 6U);
    REQUIRE(a2m09->extra_world_specs.front() == "se_key_cocafield01.blo");
    REQUIRE(a2m09->extra_world_specs.back() == "se_key_cocafield06.blo");
    REQUIRE_FALSE(a2m09->include_cgd_placements); // the plants are .blo records

    // Unknown (and case-mismatched) ids carry no mission-scoped attach.
    REQUIRE_FALSE(jc_mission_attach_plan("A1M1").has_value());
    REQUIRE_FALSE(jc_mission_attach_plan("a1m2").has_value());
    REQUIRE_FALSE(jc_mission_attach_plan("").has_value());
}

TEST_CASE("world map: sibling .cgd fallback only when no loaded container has .lod refs") {
    // A sound/particle-style container: a .pfx reference but no .lod
    // reference (the A3M19 shape: the visual building exists only as .cgd
    // placements). make_scene_blo's lod argument adds a .lod reference, so
    // the pfx-only property is built explicitly.
    Bytes pfx_only;
    {
        Bytes property;
        put_string_form1(property, "effects\\smoke.pfx");
        put_string_form2(property, "inst");
        put_top_level(pfx_only, 1000, 10.0f, 10.0f, property);
    }

    // A mission whose marker sits on the container's instance: the cover rule
    // resolves the scene to it (the reference's A3M19 shape: the container is
    // loaded, carries no .lod reference, so its sibling .cgd is the rescue).
    MissionDefinition launch_mission;
    {
        MissionObject object = make_object("CObjective", launch_mission.roots.size());
        give_objective_key(object);
        object.marker = MissionVec3{10.0f, 0.0f, 10.0f};
        launch_mission.objects.push_back(object);
        launch_mission.roots.push_back(RawPropertyNode{});
    }
    {
        const std::vector<MissionBloPayload> payloads{{"pi_key_launchcentre.blo", pfx_only}};
        const JCResult<MissionWorldMapReport> result =
            jc_map_mission_world("A9M99", launch_mission, payloads);
        REQUIRE(result.has_value());
        REQUIRE(result.value().scene == "pi_key_launchcentre.blo");
        REQUIRE(result.value().cgd_fallback);
        REQUIRE(result.value().cgd_specs == std::vector<std::string>{"pi_key_launchcentre.cgd"});
        REQUIRE(jc_mission_world_map_report(result.value())
                    .find("scene.cgd.fallback: blo=pi_key_launchcentre.blo "
                          "reason=no-lod-references\n") != std::string::npos);
    }
    // A container WITH .lod refs keeps the unchanged path.
    {
        const Bytes with_lod = make_scene_blo({{10.0f, 10.0f}}, "models\\prop.lod");
        const std::vector<MissionBloPayload> payloads{{"pi_key_launchcentre.blo", with_lod}};
        const JCResult<MissionWorldMapReport> result =
            jc_map_mission_world("A9M99", launch_mission, payloads);
        REQUIRE(result.has_value());
        REQUIRE_FALSE(result.value().cgd_fallback);
        REQUIRE(result.value().cgd_specs.empty());
    }
    // An absent primary scene payload: the decision is not taken (the
    // reference treats a missing primary as fatal; "no .lod refs" is never
    // claimed from an absent container).
    {
        const JCResult<MissionWorldMapReport> result =
            jc_map_mission_world("A9M99", launch_mission, {});
        REQUIRE(result.has_value());
        REQUIRE(result.value().fallback); // unresolved -> labelled fallback
        REQUIRE_FALSE(result.value().cgd_fallback);
    }
    // Explicit cgd=true (A1M2) never takes the fallback branch, even without
    // .lod refs: the attach plan already requests sibling .cgd for every
    // loaded container.
    {
        MissionDefinition mission;
        MissionObject object = make_object("CObjective", 0);
        give_objective_key(object);
        object.marker = MissionVec3{10.0f, 0.0f, 10.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
        const std::vector<MissionBloPayload> payloads{{"a1m2_mission.blo", pfx_only}};
        const JCResult<MissionWorldMapReport> result =
            jc_map_mission_world("A1M2", mission, payloads);
        REQUIRE(result.has_value());
        REQUIRE(result.value().attach_scoped);
        REQUIRE(result.value().include_cgd_placements);
        REQUIRE_FALSE(result.value().cgd_fallback);
        REQUIRE(jc_mission_world_map_report(result.value())
                    .find("mission.scene.attach: mission=A1M2 "
                          "extra=si_prisonfortress.blo,si_prisonfortressentrance.blo cgd=1\n") !=
                std::string::npos);
    }
    // A2M09 (cgd=false): the generic rule still applies; unresolvable extras
    // never join the .cgd specs (reference: skipped with a warning).
    {
        MissionDefinition mission;
        MissionObject object = make_object("CObjective", 0);
        give_objective_key(object);
        object.marker = MissionVec3{10.0f, 0.0f, 10.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
        const std::vector<MissionBloPayload> payloads{
            {"a2m09_mission.blo", pfx_only}, {"se_key_cocafield01.blo", pfx_only},
            // cocafield02..06 deliberately absent: unresolvable extras.
        };
        const JCResult<MissionWorldMapReport> result =
            jc_map_mission_world("A2M09", mission, payloads);
        REQUIRE(result.has_value());
        REQUIRE_FALSE(result.value().include_cgd_placements);
        REQUIRE(result.value().cgd_fallback);
        // Only the primary and the ONE resolved extra contribute specs.
        REQUIRE(result.value().cgd_specs ==
                std::vector<std::string>{"a2m09_mission.cgd", "se_key_cocafield01.cgd"});
    }
    // Sibling spelling rule: .blo suffix (any case) -> .cgd; other names kept.
    {
        const std::vector<std::string> loaded{"a.blo", "B.CGD", "dir\\c.BLO", "d.txt"};
        const std::vector<std::string> expected{"a.cgd", "B.CGD", "dir\\c.cgd", "d.txt"};
        REQUIRE(jc_sibling_cgd_specs(loaded) == expected);
    }
}

TEST_CASE("world map: determinism (same inputs, same hash; order independence)") {
    MissionDefinition mission;
    for (std::size_t i = 0; i < 3; ++i) {
        MissionObject object = make_object("CObjective", mission.roots.size());
        give_objective_key(object);
        object.marker = MissionVec3{100.0f + 100.0f * static_cast<float>(i), 0.0f, 100.0f};
        mission.objects.push_back(object);
        mission.roots.push_back(RawPropertyNode{});
    }
    const Bytes scene =
        make_scene_blo({{100.0f, 100.0f}, {200.0f, 100.0f}, {300.0f, 100.0f}}, std::string());
    const std::vector<MissionBloPayload> payloads{{"st_sea_test.blo", scene}};

    const JCResult<MissionWorldMapReport> first = jc_map_mission_world("A9M99", mission, payloads);
    const JCResult<MissionWorldMapReport> second = jc_map_mission_world("A9M99", mission, payloads);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(first.value().canonical_hash == second.value().canonical_hash);
    REQUIRE(jc_mission_world_map_report(first.value()) ==
            jc_mission_world_map_report(second.value()));
    REQUIRE(first.value().match.resolved);
    REQUIRE(first.value().match.entry == "st_sea_test.blo");
    REQUIRE(first.value().match.matched_positions == 3U);

    // Payload order with unique basenames does not change the result.
    std::vector<MissionBloPayload> reversed(payloads.rbegin(), payloads.rend());
    const JCResult<MissionWorldMapReport> reversed_result =
        jc_map_mission_world("A9M99", mission, reversed);
    REQUIRE(reversed_result.has_value());
    REQUIRE(reversed_result.value().canonical_hash == first.value().canonical_hash);

    // Same position set in a different object order: identical hash (the
    // scoring and the rect are order-independent; within-category order only
    // shuffles the query list, never its contents).
    MissionDefinition shuffled;
    for (std::size_t i = 0; i < 3; ++i) {
        MissionObject object = make_object("CObjective", shuffled.roots.size());
        give_objective_key(object);
        object.marker = MissionVec3{300.0f - 100.0f * static_cast<float>(i), 0.0f, 100.0f};
        shuffled.objects.push_back(object);
        shuffled.roots.push_back(RawPropertyNode{});
    }
    const JCResult<MissionWorldMapReport> shuffled_result =
        jc_map_mission_world("A9M99", shuffled, payloads);
    REQUIRE(shuffled_result.has_value());
    REQUIRE(shuffled_result.value().canonical_hash == first.value().canonical_hash);

    // A duplicated basename keeps the FIRST payload (order IS observable
    // there — reference parity, documented).
    const Bytes other = make_scene_blo({{-5000.0f, -5000.0f}}, std::string());
    const std::vector<MissionBloPayload> duplicated{{"st_sea_test.blo", scene},
                                                    {"st_sea_test.blo", other}};
    const JCResult<MissionWorldMapReport> duplicated_result =
        jc_map_mission_world("A9M99", mission, duplicated);
    REQUIRE(duplicated_result.has_value());
    REQUIRE(duplicated_result.value().match.entry == "st_sea_test.blo");
    REQUIRE(duplicated_result.value().match.matched_positions == 3U);
}

TEST_CASE("world map: report strings and invalid mission id") {
    MissionDefinition mission;
    MissionObject object = make_object("CObjective", mission.roots.size());
    give_objective_key(object);
    object.marker = MissionVec3{100.0f, 0.0f, 100.0f};
    mission.objects.push_back(object);
    mission.roots.push_back(RawPropertyNode{});
    // The scene carries a .lod reference, so the sibling-.cgd fallback does
    // not fire and the report holds exactly the scene + terrain lines.
    const Bytes scene = make_scene_blo({{100.0f, 100.0f}}, "models\\prop.lod");
    const std::vector<MissionBloPayload> payloads{{"st_sea_test.blo", scene}};
    const JCResult<MissionWorldMapReport> result = jc_map_mission_world("A1M1", mission, payloads);
    REQUIRE(result.has_value());
    const std::string text = jc_mission_world_map_report(result.value());
    REQUIRE(text == "mission.scene: scene=st_sea_test.blo source=cover-blo-instances "
                    "distance=0.000 matched_positions=1 fallback=0\n"
                    "mission.terrain: rect=x256..259,z256..259 "
                    "world=(100.000,100.000)-(100.000,100.000) positions=1 "
                    "source=objective/trigger/vehicle-positions\n");
    // A1M1 has no mission-scoped attach: no attach line, no cgd line.
    REQUIRE_FALSE(result.value().attach_scoped);
    REQUIRE(text.find("mission.scene.attach") == std::string::npos);
    REQUIRE(text.find("scene.cgd.fallback") == std::string::npos);

    // Empty mission id: structured invalid_argument, nothing partial.
    const JCResult<MissionWorldMapReport> invalid = jc_map_mission_world("", mission, payloads);
    REQUIRE_FALSE(invalid.has_value());
    REQUIRE(invalid.error().code == JCErrorCode::invalid_argument);
    REQUIRE(invalid.error().source == "mission_world_map");
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

namespace {

// Collects every .blo payload of the archive inventory (record order, entry
// order) for the scene index — the same set the reference's build_scene_index
// walks. Payload bytes are stored here and referenced by span afterwards.
std::vector<std::pair<std::string, std::vector<std::uint8_t>>>
collect_all_blo_payloads(ArchiveReader &reader) {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> entries = reader.list_sarc(record);
        if (!entries.has_value())
            continue; // not a SARC record
        const JCResult<std::vector<std::uint8_t>> payload = reader.read_payload(record);
        if (!payload.has_value())
            continue;
        for (const SarcEntry &entry : entries.value()) {
            if (!ends_with_ci(entry.name, ".blo") || entry.size == 0)
                continue;
            const std::uint64_t end = static_cast<std::uint64_t>(entry.offset) + entry.size;
            if (end > payload.value().size())
                continue;
            blobs.emplace_back(
                path_base(entry.name),
                std::vector<std::uint8_t>(
                    payload.value().begin() + static_cast<std::ptrdiff_t>(entry.offset),
                    payload.value().begin() + static_cast<std::ptrdiff_t>(end)));
        }
    }
    return blobs;
}

} // namespace

TEST_CASE("corpus: A1M1 maps to st_sea_puertoprimobeach.blo when JC_GAME_ROOT is set",
          "[mission][corpus][worldmap]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10): the A1M1
    // reference mapping is pinned against the remaster's observed values
    // (jcause/out/step16/a31/run.log): scene=st_sea_puertoprimobeach.blo,
    // distance=1.276, matched_positions=31, terrain rect=x443..487,z20..44,
    // world=(12053.590,-14979.870)-(14694.787,-13651.964), positions=181.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // The mission: parsed shipped A1M1 data, no hardcoded script.
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);
    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    if (!parsed.has_value()) {
        INFO(parsed.error().format());
    }
    REQUIRE(parsed.has_value());

    // The full .blo inventory feeds the cover index (reference parity: the
    // scene index walks every SARC entry once).
    auto blobs = collect_all_blo_payloads(reader.value());
    REQUIRE_FALSE(blobs.empty());
    std::vector<MissionBloPayload> views;
    views.reserve(blobs.size());
    for (const auto &[name, bytes] : blobs)
        views.push_back(MissionBloPayload{name, bytes});

    const JCResult<MissionWorldMapReport> result =
        jc_map_mission_world("A1M1", parsed.value(), views);
    REQUIRE(result.has_value());
    const MissionWorldMapReport &report = result.value();
    INFO(jc_mission_world_map_report(report));
    REQUIRE(report.match.resolved);
    REQUIRE(report.match.source == "cover-blo-instances");
    REQUIRE(report.scene == "st_sea_puertoprimobeach.blo");
    REQUIRE_FALSE(report.fallback);
    REQUIRE(report.match.matched_positions == 31U);
    REQUIRE(std::abs(report.match.distance - 1.276f) < 0.002f);
    REQUIRE(report.query_positions == 181U);
    REQUIRE(report.terrain.valid);
    REQUIRE(report.terrain.first_sample_x == 443);
    REQUIRE(report.terrain.last_sample_x == 487);
    REQUIRE(report.terrain.first_sample_z == 20);
    REQUIRE(report.terrain.last_sample_z == 44);
    REQUIRE(std::abs(report.terrain.min_world_x - 12053.590f) < 0.01f);
    REQUIRE(std::abs(report.terrain.min_world_z - (-14979.870f)) < 0.01f);
    REQUIRE(std::abs(report.terrain.max_world_x - 14694.787f) < 0.01f);
    REQUIRE(std::abs(report.terrain.max_world_z - (-13651.964f)) < 0.01f);
    // A1M1 carries no mission-scoped attach (the viewer's table starts at
    // A1M2); the cgd fallback must not fire for the matched scene.
    REQUIRE_FALSE(report.attach_scoped);
    REQUIRE_FALSE(report.cgd_fallback);

    // Determinism: the same corpus maps identically.
    const JCResult<MissionWorldMapReport> again =
        jc_map_mission_world("A1M1", parsed.value(), views);
    REQUIRE(again.has_value());
    REQUIRE(again.value().canonical_hash == report.canonical_hash);
}

TEST_CASE("corpus: catalog missions map through W1.2 and the attach table when JC_GAME_ROOT is set",
          "[mission][corpus][worldmap][catalog]") {
    // W12.1 world selection: every catalog mission resolves from the archive,
    // parses through the generic reader and maps through the W1.2 cover rule +
    // the W1.4b attach table. Pins the reference's A2M10 evidence (its
    // --mission-list=verbose line: scene we_cou_broadcastcentre.blo, 44 of 45
    // positions within 100 m, minimum 1.7268 m, terrain x189..204 z232..239)
    // and the reference's labelled A1M25 fallback. Opt-in: skips itself when
    // JC_GAME_ROOT is unset.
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
    INFO("game root: " << dir.string());

    auto blobs = collect_all_blo_payloads(reader.value());
    REQUIRE_FALSE(blobs.empty());
    std::vector<MissionBloPayload> views;
    views.reserve(blobs.size());
    for (const auto &[name, bytes] : blobs)
        views.push_back(MissionBloPayload{name, bytes});

    const MissionCatalog catalog = MissionCatalog::shipped();

    // A2M10: the second story chapter's shipped mapping evidence. The
    // reference `--mission-list=verbose` line is the pin (its N2.5 README text
    // "15 of 16" predates agent spawns in collect_positions and is stale):
    // scene we_cou_broadcastcentre.blo, 45 positions, 44 covered within 100 m,
    // minimum 1.7268 m, terrain x189..204 z232..239.
    {
        auto bytes = catalog.resolve_mission("A2M10", reader.value());
        REQUIRE(bytes.has_value());
        auto parsed = jc_parse_mission(bytes.value(), "a2m10_mission.bl");
        REQUIRE(parsed.has_value());
        const JCResult<MissionWorldMapReport> mapped =
            jc_map_mission_world("A2M10", parsed.value(), views);
        REQUIRE(mapped.has_value());
        INFO(jc_mission_world_map_report(mapped.value()));
        const MissionWorldMapReport &report = mapped.value();
        CHECK(report.match.resolved);
        CHECK(report.scene == "we_cou_broadcastcentre.blo");
        CHECK_FALSE(report.fallback);
        CHECK(report.query_positions == 45);
        CHECK(report.match.matched_positions == 44);
        CHECK(report.match.distance == Catch::Approx(1.73f).margin(0.01f));
        CHECK(report.terrain.valid);
        CHECK(report.terrain.first_sample_x == 189);
        CHECK(report.terrain.last_sample_x == 204);
        CHECK(report.terrain.first_sample_z == 232);
        CHECK(report.terrain.last_sample_z == 239);
        // Determinism: the same mission maps identically.
        const JCResult<MissionWorldMapReport> again =
            jc_map_mission_world("A2M10", parsed.value(), views);
        REQUIRE(again.has_value());
        CHECK(again.value().canonical_hash == report.canonical_hash);
    }

    // A1M2: the mission-scoped attach table drives extra containers + .cgd.
    {
        auto bytes = catalog.resolve_mission("A1M2", reader.value());
        REQUIRE(bytes.has_value());
        auto parsed = jc_parse_mission(bytes.value(), "a1m2_mission.bl");
        REQUIRE(parsed.has_value());
        const JCResult<MissionWorldMapReport> mapped =
            jc_map_mission_world("A1M2", parsed.value(), views);
        REQUIRE(mapped.has_value());
        INFO(jc_mission_world_map_report(mapped.value()));
        CHECK(mapped.value().attach_scoped);
        CHECK(mapped.value().extra_world_specs ==
              std::vector<std::string>{"si_prisonfortress.blo", "si_prisonfortressentrance.blo"});
        CHECK(mapped.value().include_cgd_placements);
    }

    // A1M25: the reference falls back here (its `--mission-list=verbose` line
    // is scene=unresolved, positions=2, terrain x454..488 z50..65): the two
    // keyed objective markers are ~2000 m apart and no single scene container
    // covers both. One CObjective root carries a marker but no string key, and
    // the reference skips that root entirely; the collection does the same, so
    // the report takes the labelled deterministic fallback and never presents
    // it as the mission area.
    {
        auto bytes = catalog.resolve_mission("A1M25", reader.value());
        REQUIRE(bytes.has_value());
        auto parsed = jc_parse_mission(bytes.value(), "a1m25_mission.bl");
        REQUIRE(parsed.has_value());
        const JCResult<MissionWorldMapReport> mapped =
            jc_map_mission_world("A1M25", parsed.value(), views);
        REQUIRE(mapped.has_value());
        INFO(jc_mission_world_map_report(mapped.value()));
        const MissionWorldMapReport &report = mapped.value();
        CHECK(report.fallback);
        CHECK_FALSE(report.match.resolved);
        CHECK(report.scene == std::string(kMissionFallbackScene));
        CHECK(report.note == std::string(kMissionFallbackNote));
        CHECK(report.query_positions == 2);
        CHECK(report.terrain.valid);
        CHECK(report.terrain.first_sample_x == 454);
        CHECK(report.terrain.last_sample_x == 488);
        CHECK(report.terrain.first_sample_z == 50);
        CHECK(report.terrain.last_sample_z == 65);
        const JCResult<MissionWorldMapReport> again =
            jc_map_mission_world("A1M25", parsed.value(), views);
        REQUIRE(again.has_value());
        CHECK(again.value().canonical_hash == report.canonical_hash);
    }
}
