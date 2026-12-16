#include "archive/archive_reader.hpp"
#include "mission/mission_csv.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {
std::vector<std::uint8_t> bytes_of(std::string_view text) {
    return std::vector<std::uint8_t>(text.begin(), text.end());
}
std::span<const std::uint8_t> span_of(const std::vector<std::uint8_t> &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}
} // namespace

TEST_CASE("mission csv decodes a valid #D# row", "[mission][csv]") {
    const std::string csv = "#D#objective_m01_1_a#D#,#D#Meet with Sheldon in El Rosario#D#\n";
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.size() == 1);
    REQUIRE_FALSE(table.empty());
    REQUIRE(table.entries[0].first == "objective_m01_1_a");
    REQUIRE(table.entries[0].second == "Meet with Sheldon in El Rosario");
    const std::string *found = table.find("objective_m01_1_a");
    REQUIRE(found != nullptr);
    REQUIRE(*found == "Meet with Sheldon in El Rosario");
    // A missing key returns nullptr; no value is ever invented.
    REQUIRE(table.find("objective_missing") == nullptr);
}

TEST_CASE("mission csv keeps the English column from a multilingual row", "[mission][csv]") {
    // The shipped A1M1 shape: key, English, then further language columns. The
    // reader maps key -> the second (English) column and ignores the rest.
    const std::string csv = "#D#objective_m01_1_a#D#,#D#Meet with Sheldon in El Rosario#D#,"
                            "#D#Retrouvez Sheldon a El Rosario.#D#,#D#Treffen Sie sich.#D#,"
                            "#D#Reunete con Sheldon.#D#,#D#Incontrati con Sheldon.#D#,#D##D#,"
                            "#D#Mot Sheldon.#D#\n";
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.size() == 1);
    REQUIRE(table.entries[0].first == "objective_m01_1_a");
    REQUIRE(table.entries[0].second == "Meet with Sheldon in El Rosario");
}

TEST_CASE("mission csv treats #D# as the delimiter, not the comma", "[mission][csv]") {
    // English dialogue contains bare commas; the #D# marker, not the comma, is
    // the field delimiter (docs section 8.1).
    const std::string csv = "#D#mission_line#D#,#D#Hey Rico, I'm over here, buddy.#D#\n";
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.size() == 1);
    REQUIRE(table.entries[0].first == "mission_line");
    REQUIRE(table.entries[0].second == "Hey Rico, I'm over here, buddy.");
}

TEST_CASE("mission csv find is ASCII case-insensitive", "[mission][csv]") {
    // CSV keys are authored lowercase; .bl keys are upper-case. find() folds
    // ASCII case so OBJECTIVE_M01_1_a resolves against objective_m01_1_a.
    const std::string csv = "#D#objective_m01_1_a#D#,#D#Meet with Sheldon in El Rosario#D#\n";
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.find("objective_m01_1_a") != nullptr);
    REQUIRE(table.find("OBJECTIVE_M01_1_A") != nullptr);
    REQUIRE(table.find("Objective_M01_1_A") != nullptr);
    // The stored key stays verbatim (lowercase as authored); nothing rewritten.
    REQUIRE(table.entries[0].first == "objective_m01_1_a");
    // A different key of the same length still misses.
    REQUIRE(table.find("objective_m01_1_b") == nullptr);
}

TEST_CASE("mission csv skips malformed rows and keeps valid ones", "[mission][csv]") {
    const std::string csv =
        "garbage line without markers\n"     // no #D# -> skipped
        "#D#only_one_field#D#\n"             // one field -> skipped
        "#D##D#,#D#text with empty key#D#\n" // empty key -> skipped
        "#D#empty_english#D#,#D##D#\n"       // empty English -> skipped
        "#D#key#D#,#D#truncated row\n"       // unclosed English -> skipped
        "#D#objective_m01_1_a#D#,#D#Meet with Sheldon in El Rosario#D#\n"; // valid
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.size() == 1);
    REQUIRE(table.entries[0].first == "objective_m01_1_a");
    REQUIRE(table.entries[0].second == "Meet with Sheldon in El Rosario");
}

TEST_CASE("mission csv handles empty input, BOM and CRLF", "[mission][csv]") {
    // Empty input yields an empty table; the parse never fails.
    const std::span<const std::uint8_t> empty{};
    const MissionCsvTable empty_table = jc_parse_mission_csv(empty);
    REQUIRE(empty_table.empty());
    REQUIRE(empty_table.size() == 0);
    REQUIRE(empty_table.find("anything") == nullptr);

    // A leading UTF-8 BOM is ignored; the first key is not corrupted.
    const std::string with_bom = "\xEF\xBB\xBF#D#objective_m01_1_b#D#,#D#Help Sheldon#D#\n";
    const MissionCsvTable bom_table = jc_parse_mission_csv(span_of(bytes_of(with_bom)));
    REQUIRE(bom_table.size() == 1);
    REQUIRE(bom_table.entries[0].first == "objective_m01_1_b");

    // CRLF line endings: the CR never lands in a field.
    const std::string crlf = "#D#a#D#,#D#Alpha#D#\r\n#D#b#D#,#D#Beta#D#\r\n";
    const MissionCsvTable crlf_table = jc_parse_mission_csv(span_of(bytes_of(crlf)));
    REQUIRE(crlf_table.size() == 2);
    REQUIRE(crlf_table.entries[0].first == "a");
    REQUIRE(crlf_table.entries[0].second == "Alpha");
    REQUIRE(crlf_table.entries[1].first == "b");
    REQUIRE(crlf_table.entries[1].second == "Beta");
}

TEST_CASE("mission csv preserves file order and duplicate keys", "[mission][csv]") {
    // Entries keep file order; a duplicate key keeps both rows and find()
    // returns the first, deterministically.
    const std::string csv = "#D#z_key#D#,#D#Zed#D#\n"
                            "#D#a_key#D#,#D#Abe#D#\n"
                            "#D#z_key#D#,#D#Zed again#D#\n";
    const MissionCsvTable table = jc_parse_mission_csv(span_of(bytes_of(csv)));
    REQUIRE(table.size() == 3);
    REQUIRE(table.entries[0].first == "z_key");
    REQUIRE(table.entries[1].first == "a_key");
    REQUIRE(table.entries[2].first == "z_key");
    const std::string *found = table.find("z_key");
    REQUIRE(found != nullptr);
    REQUIRE(*found == "Zed");
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------
TEST_CASE("corpus: a1m1_mission.csv objective text when JC_GAME_ROOT is set",
          "[mission][csv][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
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
    const std::vector<SarcMatch> csv_matches = reader.value().find_entries("a1m1_mission.csv");
    REQUIRE_FALSE(csv_matches.empty());
    auto csv = reader.value().read_entry(csv_matches.front().record, csv_matches.front().name);
    REQUIRE(csv);
    const MissionCsvTable table = jc_parse_mission_csv(csv.value());
    INFO("csv entries: " << table.size());
    REQUIRE(table.size() > 0);
    // The first A1M1 objective (docs section 8.1): OBJECTIVE_M01_1_a =
    // "Meet with Sheldon in El Rosario". The .bl key is upper-case, the CSV key
    // lower-case; the case-insensitive find resolves it.
    const std::string *english = table.find("OBJECTIVE_M01_1_a");
    REQUIRE(english != nullptr);
    INFO("objective text: " << *english);
    REQUIRE(*english == "Meet with Sheldon in El Rosario");
}
