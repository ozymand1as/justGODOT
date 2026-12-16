#include "archive/archive_reader.hpp"
#include "archive/asset_store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

void push_le32(std::vector<std::uint8_t> &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void push_bytes(std::vector<std::uint8_t> &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

// Builds one in-memory SARC record image with a single entry.
std::vector<std::uint8_t> make_sarc_record(std::string_view name, std::string_view payload) {
    std::vector<std::uint8_t> bytes;
    push_le32(bytes, 4);
    push_bytes(bytes, "SARC");
    push_le32(bytes, 1);
    const std::uint32_t table_size = 4 + static_cast<std::uint32_t>(name.size()) + 8;
    push_le32(bytes, table_size);
    push_le32(bytes, static_cast<std::uint32_t>(name.size()));
    push_bytes(bytes, name);
    push_le32(bytes, 16 + table_size);
    push_le32(bytes, static_cast<std::uint32_t>(payload.size()));
    push_bytes(bytes, payload);
    return bytes;
}

// One-page archives: pc0..pc4 each exactly 0x800 bytes so the cumulative
// stream aligns with the page grid. Record images are zero-padded to the
// page; trailing zeros after a SARC entry table are inert.
std::vector<std::uint8_t> padded(std::vector<std::uint8_t> image) {
    image.resize(0x800, 0);
    return image;
}

std::vector<std::vector<std::uint8_t>> make_archives() {
    std::vector<std::vector<std::uint8_t>> archives(5);
    archives[0] = padded(make_sarc_record("Alpha.RBM", "AAA"));  // page 0
    archives[1] = padded(make_sarc_record("alpha.rbm", "CCC"));  // page 1 (duplicate name)
    archives[2] = padded(std::vector<std::uint8_t>(0x40, 0xEE)); // page 2 (non-SARC)
    archives[3] = padded(make_sarc_record("C:\\build\\delta.pfx", "DDD")); // page 3
    return archives;
}

std::vector<std::uint8_t> make_pc_tab() {
    std::vector<std::uint8_t> bytes;
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    push_le32(bytes, 5);
    // Sorted strictly ascending by opaque id, as shipped.
    push_le32(bytes, 10);
    push_le32(bytes, 0);
    push_le32(bytes, 0x800);
    push_le32(bytes, 20);
    push_le32(bytes, 1);
    push_le32(bytes, 0x800);
    push_le32(bytes, 30);
    push_le32(bytes, 2);
    push_le32(bytes, 0x40);
    push_le32(bytes, 40);
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    return bytes;
}

JCResult<ArchiveReader> make_reader() {
    return ArchiveReader::open_from_memory(make_pc_tab(), make_archives());
}

} // namespace

TEST_CASE("ArchiveReader opens in-memory fixtures and finds records by id", "[archive]") {
    auto reader = make_reader();
    REQUIRE(reader);
    REQUIRE(reader.value().table().records().size() == 4);
    REQUIRE(reader.value().archive_sizes().size() == 5);
    REQUIRE(reader.value().archive_names()[0] == "pc0.arc");
    REQUIRE(reader.value().archive_names()[4] == "pc4.arc");

    const auto found = reader.value().find_record(20);
    REQUIRE(found.has_value());
    REQUIRE(found->page == 1);
    REQUIRE_FALSE(reader.value().find_record(999).has_value());
}

TEST_CASE("ArchiveReader rejects inconsistent in-memory inputs", "[archive]") {
    SECTION("archive count mismatch") {
        auto reader = ArchiveReader::open_from_memory(make_pc_tab(),
                                                      std::vector<std::vector<std::uint8_t>>(4));
        REQUIRE_FALSE(reader);
        REQUIRE(reader.error().code == JCErrorCode::invalid_argument);
    }

    SECTION("bad pc.tab image") {
        auto reader = ArchiveReader::open_from_memory(std::vector<std::uint8_t>(4), {});
        REQUIRE_FALSE(reader);
        REQUIRE(reader.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("ArchiveReader maps records cumulatively and rejects bad ranges", "[archive]") {
    auto reader = make_reader();
    REQUIRE(reader);
    const auto record = reader.value().find_record(20);
    REQUIRE(record.has_value());

    auto mapped = reader.value().map_record(*record);
    REQUIRE(mapped);
    REQUIRE(mapped.value().archive_index == 1);
    REQUIRE(mapped.value().file_offset == 0); // pc1 record starts at offset zero
    REQUIRE(mapped.value().describe() == "pc1.arc@0x0+0x800");

    SECTION("crossing an ARC boundary fails") {
        PcTabRecord crossing;
        crossing.id = 20;
        crossing.page = 0;
        crossing.size = 0x900; // pc0 is only 0x800 bytes
        auto bad = reader.value().map_record(crossing);
        REQUIRE_FALSE(bad);
        REQUIRE(bad.error().code == JCErrorCode::malformed);
        REQUIRE(bad.error().reason.find("boundary") != std::string::npos);
    }

    SECTION("outside the stream fails") {
        PcTabRecord outside;
        outside.id = 20;
        outside.page = 0xFFFFFF;
        outside.size = 0x10;
        auto bad = reader.value().map_record(outside);
        REQUIRE_FALSE(bad);
        REQUIRE(bad.error().code == JCErrorCode::out_of_range);
    }
}

TEST_CASE("ArchiveReader reads bounded payloads and SARC containers", "[archive]") {
    auto reader = make_reader();
    REQUIRE(reader);

    SECTION("SARC record payload") {
        const auto record = reader.value().find_record(10);
        REQUIRE(record.has_value());
        auto payload = reader.value().read_payload(*record);
        REQUIRE(payload);
        REQUIRE(payload.value().size() == 0x800);

        auto sarc = reader.value().read_sarc(*record);
        REQUIRE(sarc);
        REQUIRE(sarc.value().entries().size() == 1);
        REQUIRE(sarc.value().entries()[0].name == "Alpha.RBM");

        auto listed = reader.value().list_sarc(*record);
        REQUIRE(listed);
        REQUIRE(listed.value().size() == 1);
    }

    SECTION("non-SARC record") {
        const auto record = reader.value().find_record(30);
        REQUIRE(record.has_value());
        auto is_sarc = reader.value().is_sarc_record(*record);
        REQUIRE(is_sarc);
        REQUIRE_FALSE(is_sarc.value());
        REQUIRE_FALSE(reader.value().read_sarc(*record));
    }

    SECTION("SARC records sniff as SARC") {
        const auto record = reader.value().find_record(40);
        REQUIRE(record.has_value());
        auto is_sarc = reader.value().is_sarc_record(*record);
        REQUIRE(is_sarc);
        REQUIRE(is_sarc.value());
    }
}

TEST_CASE("ArchiveReader lookup keeps record order then entry order", "[archive]") {
    auto reader = make_reader();
    REQUIRE(reader);

    SECTION("duplicate names across records") {
        const std::vector<SarcMatch> matches = reader.value().find_entries("ALPHA.RBM");
        REQUIRE(matches.size() == 2);
        REQUIRE(matches[0].record.id == 10);
        REQUIRE(matches[1].record.id == 20);
        REQUIRE(matches[0].provenance() == JCProvenance::decoded);
    }

    SECTION("slash equivalence and basename matching") {
        REQUIRE(reader.value().find_entries("alpha.rbm").size() == 2);
        const std::vector<SarcMatch> delta = reader.value().find_entries("delta.pfx");
        REQUIRE(delta.size() == 1);
        REQUIRE(delta[0].name == "C:\\build\\delta.pfx");
        REQUIRE(reader.value().find_entries("nope.rbm").empty());
    }

    SECTION("read_entry returns the matching payload") {
        const auto record = reader.value().find_record(40);
        REQUIRE(record.has_value());
        auto data = reader.value().read_entry(*record, "DELTA.PFX");
        REQUIRE(data);
        REQUIRE(std::string(data.value().begin(), data.value().end()) == "DDD");

        auto missing = reader.value().read_entry(*record, "ghost.rbm");
        REQUIRE_FALSE(missing);
        REQUIRE(missing.error().code == JCErrorCode::out_of_range);
    }
}

TEST_CASE("AssetStore loads handles over the archive reader", "[archive]") {
    auto reader = make_reader();
    REQUIRE(reader);
    AssetStore store(std::make_shared<ArchiveReader>(std::move(reader.value())));

    SECTION("whole record handle") {
        AssetHandle handle;
        handle.record_id = 10;
        auto located = store.locate(handle);
        REQUIRE(located);
        REQUIRE(located.value().archive_name == "pc0.arc");

        auto data = store.load(handle);
        REQUIRE(data);
        REQUIRE(data.value().size() == 0x800);
    }

    SECTION("entry handle") {
        AssetHandle handle;
        handle.record_id = 40;
        handle.entry_name = "delta.pfx";
        auto data = store.load(handle);
        REQUIRE(data);
        REQUIRE(std::string(data.value().begin(), data.value().end()) == "DDD");
        REQUIRE_FALSE(handle.is_record());
    }

    SECTION("unknown record id") {
        AssetHandle handle;
        handle.record_id = 12345;
        REQUIRE_FALSE(store.load(handle));
        REQUIRE_FALSE(store.locate(handle));
    }
}

TEST_CASE("corpus: full archive validates when JC_GAME_ROOT is set", "[archive][corpus]") {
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

    // Exact shipped counts and zero structural failures (plan section 10.2).
    REQUIRE(reader.value().table().records().size() == 7000);

    std::size_t sarc_count = 0;
    std::size_t entry_count = 0;
    for (const PcTabRecord &record : reader.value().table().records()) {
        auto mapped = reader.value().map_record(record);
        REQUIRE(mapped); // every shipped record maps inside the stream
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value()) {
            continue;
        }
        auto entries = reader.value().list_sarc(record);
        REQUIRE(entries); // zero structural failures across the corpus
        ++sarc_count;
        entry_count += entries.value().size();
    }
    REQUIRE(sarc_count == 3309);
    REQUIRE(entry_count == 199902);
    INFO("records=7000 sarcs=" << sarc_count << " entries=" << entry_count);

    // Lookup exercise: the first entry of the first SARC record must be
    // findable verbatim, lowercased, with the other slash, and as a basename.
    std::optional<PcTabRecord> first;
    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (is_sarc.value()) {
            first = record;
            break;
        }
    }
    REQUIRE(first.has_value());
    auto first_entries = reader.value().list_sarc(*first);
    REQUIRE(first_entries);
    REQUIRE_FALSE(first_entries.value().empty());
    const std::string name = first_entries.value()[0].name;
    REQUIRE_FALSE(reader.value().find_entries(name).empty());

    std::string lowered = name;
    for (char &character : lowered) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    REQUIRE_FALSE(reader.value().find_entries(lowered).empty());

    std::string flipped = name;
    for (char &character : flipped) {
        if (character == '/') {
            character = '\\';
        } else if (character == '\\') {
            character = '/';
        }
    }
    REQUIRE_FALSE(reader.value().find_entries(flipped).empty());

    const std::size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos && slash + 1 < name.size()) {
        REQUIRE_FALSE(reader.value().find_entries(name.substr(slash + 1)).empty());
    }
}
