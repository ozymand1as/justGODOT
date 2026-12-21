// W12.1 mission catalog tests: the single shipped mission table, archive
// resolution, labelled misses and the deterministic census. Synthetic archive
// fixtures only in the always-on cases; the full-corpus case is opt-in via
// JC_GAME_ROOT and skips itself when the variable is unset.
//
// Evidence: the reference install's SARC inventory (201 `.bl` entries) and
// jcause/remaster/gameplay/mission_catalog.{hpp,cpp} (the same classification
// census: 21 story missions, 123 activities, 6 areas, 22 briefings, 29 global
// tables). No original assets are read or written in the CI-safe cases.

#include "mission/mission_catalog.hpp"
#include "mission/mission_world_map.hpp"

#include "archive/archive_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

void push_le32(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void push_bytes(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

// One in-memory SARC v4 record image with several named entries (the same
// layout as the single-entry fixture in test_game_content.cpp).
Bytes make_sarc_record(const std::vector<std::pair<std::string, std::string>> &entries) {
    std::uint32_t table_size = 0;
    for (const auto &[name, payload] : entries) {
        (void)payload;
        table_size += 4 + static_cast<std::uint32_t>(name.size()) + 8;
    }
    Bytes bytes;
    push_le32(bytes, 4);
    push_bytes(bytes, "SARC");
    push_le32(bytes, 1);
    push_le32(bytes, table_size);
    std::uint32_t offset = 16 + table_size;
    for (const auto &[name, payload] : entries) {
        push_le32(bytes, static_cast<std::uint32_t>(name.size()));
        push_bytes(bytes, name);
        push_le32(bytes, offset);
        push_le32(bytes, static_cast<std::uint32_t>(payload.size()));
        offset += static_cast<std::uint32_t>(payload.size());
    }
    for (const auto &[name, payload] : entries) {
        (void)name;
        push_bytes(bytes, payload);
    }
    return bytes;
}

Bytes padded(Bytes image) {
    image.resize(0x800, 0);
    return image;
}

// One pc.tab record (id 10, page 0, size 0x800) over five archive pages (the
// shipped archive count is a fixed format constant).
Bytes make_pc_tab() {
    Bytes bytes;
    push_le32(bytes, 3); // version
    push_le32(bytes, 0x800);
    push_le32(bytes, 5); // archive count
    push_le32(bytes, 10);
    push_le32(bytes, 0);
    push_le32(bytes, 0x800);
    return bytes;
}

// Three shipped mission entries plus one non-mission entry the catalog never
// names; the remaining four archive pages are inert.
std::vector<Bytes> make_archives() {
    std::vector<Bytes> archives(5);
    archives[0] = padded(make_sarc_record({
        {"C:\\build\\missions\\a1m1_mission.bl", "A1M1_BYTES"},
        {"C:\\build\\missions\\a2m10_mission.bl", "A2M10_BYTES"},
        {"a1m2_mission.bl", "A1M2_BYTES"},
        {"C:\\build\\global\\unrelated.bl", "OTHER"},
    }));
    for (std::size_t index = 1; index < archives.size(); ++index) {
        archives[index] = padded(Bytes(0x40, 0xEE));
    }
    return archives;
}

JCResult<ArchiveReader> make_archive() {
    return ArchiveReader::open_from_memory(make_pc_tab(), make_archives());
}

} // namespace

TEST_CASE("mission catalog: shipped table census matches the reference inventory",
          "[mission][catalog][W12]") {
    const std::span<const ShippedMissionRecord> table = jc_shipped_missions();
    REQUIRE(table.size() == 201U);

    std::map<MissionCategory, std::size_t> by_category;
    std::set<std::string> unique_ids;
    std::string previous;
    for (const ShippedMissionRecord &record : table) {
        ++by_category[record.category];
        unique_ids.insert(record.id);
        CHECK_FALSE(record.id.empty());
        CHECK_FALSE(record.display_name.empty());
        CHECK_FALSE(record.archive_name.empty());
        CHECK(previous < record.id); // strictly ascending: deterministic order
        previous = record.id;
    }
    CHECK(unique_ids.size() == table.size());
    // The reference census (jcause/remaster/README.md N2.5): 21 story
    // missions, 123 activities, 6 employer-location areas, 22 briefings and
    // 29 global tables.
    CHECK(by_category[MissionCategory::mission] == 21U);
    CHECK(by_category[MissionCategory::activity] == 123U);
    CHECK(by_category[MissionCategory::area] == 6U);
    CHECK(by_category[MissionCategory::briefing] == 22U);
    CHECK(by_category[MissionCategory::global] == 29U);
    CHECK(by_category.size() == 5U);

    // The stable table: same rows, same catalog hash every call.
    MissionCatalog first = MissionCatalog::shipped();
    MissionCatalog second = MissionCatalog::shipped();
    REQUIRE(first.size() == 201U);
    CHECK(first.ids() == second.ids());
    CHECK(first.canonical_hash() == second.canonical_hash());
    CHECK(first.ids().size() == 201U);
    CHECK(first.ids().front() == "A1M1");
    CHECK(first.ids().back() == "WSMDEBUG");
}

TEST_CASE("mission catalog: shipped metadata resolves by id", "[mission][catalog][W12]") {
    const MissionCatalog catalog = MissionCatalog::shipped();

    const MissionCatalogEntry *a1m1 = catalog.find("A1M1");
    REQUIRE(a1m1 != nullptr);
    CHECK(a1m1->shipped);
    CHECK(a1m1->display_name == "A1M01");
    CHECK(a1m1->archive_name == "a1m1_mission.bl");
    CHECK(a1m1->category == MissionCategory::mission);
    CHECK(a1m1->definition.roots.empty()); // metadata only: parsed on demand

    // The shipped missions.bl labels the a2m10 chapter A1M10; the label is
    // kept verbatim (never corrected) while the id follows the file name.
    const MissionCatalogEntry *a2m10 = catalog.find("A2M10");
    REQUIRE(a2m10 != nullptr);
    CHECK(a2m10->display_name == "A1M10");
    CHECK(a2m10->archive_name == "a2m10_mission.bl");

    const MissionCatalogEntry *a1m25 = catalog.find("A1M25");
    REQUIRE(a1m25 != nullptr);
    CHECK(a1m25->archive_name == "a1m25_mission.bl");

    // Derived ids for the other categories.
    const MissionCatalogEntry *missions_table = catalog.find("MISSIONS");
    REQUIRE(missions_table != nullptr);
    CHECK(missions_table->archive_name == "missions.bl");
    CHECK(missions_table->category == MissionCategory::global);
    const MissionCatalogEntry *frontend = catalog.find("FRONTENDPC");
    REQUIRE(frontend != nullptr);
    CHECK(frontend->archive_name == "frontend_pc.bl");
    const MissionCatalogEntry *side = catalog.find("BENITOSIDEMSTEAL1A");
    REQUIRE(side != nullptr);
    CHECK(side->category == MissionCategory::activity);

    CHECK(std::string(jc_mission_category_name(MissionCategory::mission)) == "mission");
    CHECK(std::string(jc_mission_category_name(MissionCategory::activity)) == "activity");
    CHECK(std::string(jc_mission_category_name(MissionCategory::area)) == "area");
    CHECK(std::string(jc_mission_category_name(MissionCategory::briefing)) == "briefing");
    CHECK(std::string(jc_mission_category_name(MissionCategory::global)) == "global");
}

TEST_CASE("mission catalog: resolves shipped entries from a synthetic archive",
          "[mission][catalog][W12]") {
    JCResult<ArchiveReader> reader = make_archive();
    REQUIRE(reader);

    MissionCatalog catalog = MissionCatalog::shipped();
    const JCResult<std::vector<std::uint8_t>> a1m1 =
        catalog.resolve_mission("A1M1", reader.value());
    REQUIRE(a1m1.has_value());
    CHECK(std::string(a1m1.value().begin(), a1m1.value().end()) == "A1M1_BYTES");

    // Bare basename in the table matches the stored full build path.
    const JCResult<std::vector<std::uint8_t>> a2m10 =
        catalog.resolve_mission("A2M10", reader.value());
    REQUIRE(a2m10.has_value());
    CHECK(std::string(a2m10.value().begin(), a2m10.value().end()) == "A2M10_BYTES");

    // A catalog entry the archive does not carry is a labelled miss, not a
    // crash and not a silent skip.
    const JCResult<std::vector<std::uint8_t>> missing =
        catalog.resolve_mission("A1M3", reader.value());
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == JCErrorCode::out_of_range);
    CHECK(missing.error().source == "mission_catalog");
    CHECK(missing.error().reason.find("A1M3") != std::string::npos);
    CHECK(missing.error().reason.find("a1m3_mission.bl") != std::string::npos);

    // An id the catalog does not carry is named in the miss.
    const JCResult<std::vector<std::uint8_t>> unknown =
        catalog.resolve_mission("NOPE", reader.value());
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == JCErrorCode::out_of_range);
    CHECK(unknown.error().reason.find("NOPE") != std::string::npos);

    // An entry registered without an archive name fails with invalid_argument.
    MissionCatalog plain;
    REQUIRE(plain.add("PLAIN", MissionDefinition{}).has_value());
    const JCResult<std::vector<std::uint8_t>> no_name =
        plain.resolve_mission("PLAIN", reader.value());
    REQUIRE_FALSE(no_name.has_value());
    CHECK(no_name.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("mission catalog: census labels every unresolved entry deterministically",
          "[mission][catalog][W12]") {
    JCResult<ArchiveReader> reader = make_archive();
    REQUIRE(reader);

    const MissionCatalog catalog = MissionCatalog::shipped();
    const MissionCatalogCensus census = catalog.census(reader.value());
    CHECK(census.total == 201U);
    CHECK(census.resolved == 3U);
    CHECK(census.unresolved == 198U);
    REQUIRE(census.misses.size() == 198U);
    CHECK(census.resolved_bytes == std::string_view("A1M1_BYTES").size() +
                                       std::string_view("A2M10_BYTES").size() +
                                       std::string_view("A1M2_BYTES").size());

    // Every miss names a real catalog id and a non-empty reason; catalog
    // order is the miss order (deterministic).
    for (std::size_t index = 0; index < census.misses.size(); ++index) {
        const MissionCatalogMiss &miss = census.misses[index];
        CHECK(catalog.find(miss.id) != nullptr);
        CHECK_FALSE(miss.archive_name.empty());
        CHECK_FALSE(miss.reason.empty());
        CHECK(miss.reason.find(miss.archive_name) != std::string::npos);
    }
    CHECK(census.misses.front().id == "A1M1BRIEFING");
    CHECK(census.misses.back().id == "WSMDEBUG");

    const MissionCatalogCensus again = catalog.census(reader.value());
    CHECK(again.canonical_hash == census.canonical_hash);
    CHECK(again.resolved == census.resolved);
    CHECK(again.unresolved == census.unresolved);
    CHECK(again.resolved_bytes == census.resolved_bytes);
    for (std::size_t index = 0; index < census.misses.size(); ++index) {
        CHECK(again.misses[index].id == census.misses[index].id);
        CHECK(again.misses[index].reason == census.misses[index].reason);
    }
}

TEST_CASE("mission catalog: attach table stays the W1.2 mission-scoped table",
          "[mission][catalog][W12]") {
    // W12.1 reuses the W1.2 attach table unchanged: only the evidenced
    // missions are scoped, everything else is the default load.
    CHECK(jc_mission_attach_plan("A1M1") == std::nullopt);
    const std::optional<MissionWorldAttach> a1m2 = jc_mission_attach_plan("A1M2");
    REQUIRE(a1m2.has_value());
    CHECK(a1m2->extra_world_specs ==
          std::vector<std::string>{"si_prisonfortress.blo", "si_prisonfortressentrance.blo"});
    CHECK(a1m2->include_cgd_placements);
    CHECK(jc_mission_attach_plan("A3M15").has_value());
    CHECK(jc_mission_attach_plan("A3M20").has_value());
    CHECK(jc_mission_attach_plan("A2M16").has_value());
    CHECK(jc_mission_attach_plan("A2M09").has_value());
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: every shipped mission resolves and parses when JC_GAME_ROOT is set",
          "[mission][corpus][catalog][W12]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    JCResult<ArchiveReader> reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    const MissionCatalog catalog = MissionCatalog::shipped();
    const MissionCatalogCensus census = catalog.census(reader.value());
    INFO("total=" << census.total << " resolved=" << census.resolved
                  << " unresolved=" << census.unresolved << " bytes=" << census.resolved_bytes);
    for (const MissionCatalogMiss &miss : census.misses) {
        INFO("unresolved " << miss.id << " (" << miss.archive_name << "): " << miss.reason);
    }
    CHECK(census.total == 201U);
    CHECK(census.resolved == 201U);
    CHECK(census.unresolved == 0U);
    CHECK(census.misses.empty());
    CHECK(census.resolved_bytes > 0U);

    // Data-driven loading: every shipped entry parses through the one generic
    // mission reader. A parse failure is named, never silently skipped.
    std::size_t parsed = 0;
    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        const JCResult<std::vector<std::uint8_t>> bytes =
            catalog.resolve_mission(record.id, reader.value());
        REQUIRE(bytes.has_value());
        const JCResult<MissionDefinition> definition =
            jc_parse_mission(bytes.value(), record.archive_name);
        if (!definition.has_value()) {
            INFO("parse failed for " << record.id << ": " << definition.error().format());
        }
        CHECK(definition.has_value());
        if (definition.has_value()) {
            ++parsed;
        }
    }
    CHECK(parsed == 201U);
}
