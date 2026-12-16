#include "archive/sarc_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

struct SarcRec {
    std::string name;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
};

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

// Builds a SARC container with the given entries, zero padding inside the
// entry table and a trailing payload. Entry offsets are absolute and must be
// provided by the caller at or beyond the payload start.
std::vector<std::uint8_t> make_sarc(std::uint32_t variant, const std::vector<SarcRec> &records,
                                    std::string_view payload, std::size_t padding_bytes = 0) {
    std::vector<std::uint8_t> table;
    for (const SarcRec &record : records) {
        push_le32(table, static_cast<std::uint32_t>(record.name.size()));
        push_bytes(table, record.name);
        push_le32(table, record.offset);
        push_le32(table, record.size);
    }
    for (std::size_t i = 0; i < padding_bytes; ++i) {
        table.push_back(0);
    }

    std::vector<std::uint8_t> bytes;
    push_le32(bytes, 4);
    push_bytes(bytes, "SARC");
    push_le32(bytes, variant);
    push_le32(bytes, static_cast<std::uint32_t>(table.size()));
    bytes.insert(bytes.end(), table.begin(), table.end());
    push_bytes(bytes, payload);
    return bytes;
}

// Payload start of a container built by make_sarc with the given names.
std::uint32_t payload_start(const std::vector<SarcRec> &records, std::size_t padding_bytes = 0) {
    std::size_t table = 0;
    for (const SarcRec &record : records) {
        table += 4 + record.name.size() + 8;
    }
    return static_cast<std::uint32_t>(16 + table + padding_bytes);
}

} // namespace

TEST_CASE("SARC parses the shipped header shape and keeps variant", "[archive]") {
    const std::vector<SarcRec> records = {
        SarcRec{"Alpha.RBM", payload_start(std::vector<SarcRec>{SarcRec{"Alpha.RBM"}}), 5}};
    const std::vector<std::uint8_t> bytes = make_sarc(2, records, "HELLO");
    auto parsed = Sarc::parse(bytes, "test.sarc");
    REQUIRE(parsed);
    REQUIRE(parsed.value().header().variant == 2);
    REQUIRE(parsed.value().header().entry_table_size == 4 + 9 + 8);
    REQUIRE(parsed.value().header().data_offset() == 37);
    REQUIRE(parsed.value().entries().size() == 1);
    REQUIRE(parsed.value().entries()[0].name == "Alpha.RBM");
    REQUIRE(parsed.value().entries()[0].offset == 37);
    REQUIRE(parsed.value().entries()[0].size == 5);
    REQUIRE(parsed.value().entries()[0].index == 0);

    const std::span<const std::uint8_t> data = parsed.value().entry_data(0);
    REQUIRE(std::string(data.begin(), data.end()) == "HELLO");
    REQUIRE(Sarc::provenance() == JCProvenance::decoded);
}

TEST_CASE("SARC lookup is case-insensitive, slash-equal and basename-matching", "[archive]") {
    const std::vector<SarcRec> records = {
        SarcRec{"data\\Foo.RBM", 0, 0},
        SarcRec{"bar.log", 0, 0},
        SarcRec{"data\\foo.rbm", 0, 0},
        SarcRec{"qux.txt", 0, 0},
    };
    const std::uint32_t start = payload_start(records);
    std::vector<SarcRec> fixed;
    std::uint32_t offset = start;
    for (const SarcRec &record : records) {
        fixed.push_back(SarcRec{record.name, offset, 3});
        offset += 3;
    }
    const std::vector<std::uint8_t> bytes = make_sarc(1, fixed, "AAAAABBBCCCDDD");
    auto parsed = Sarc::parse(bytes);
    REQUIRE(parsed);
    REQUIRE(parsed.value().entries().size() == 4);

    // Exact and case-insensitive; entries 0 and 2 differ only by case, so
    // both match and keep entry order.
    REQUIRE(parsed.value().find("data\\Foo.RBM") == std::vector<std::size_t>({0, 2}));
    REQUIRE(parsed.value().find("DATA/foo.rbm") == std::vector<std::size_t>({0, 2}));

    // '\' and '/' compare equal.
    REQUIRE(parsed.value().find("Data/Foo.RBM") == std::vector<std::size_t>({0, 2}));

    // Bare basename matches a full build path.
    REQUIRE(parsed.value().find("foo.rbm") == std::vector<std::size_t>({0, 2}));

    // Full build path query matches a bare entry name.
    REQUIRE(parsed.value().find("C:\\p4_build\\bar.log") == std::vector<std::size_t>({1}));

    // Duplicates keep entry order; misses are empty.
    REQUIRE(parsed.value().find("missing.rbm").empty());
}

TEST_CASE("SARC prefix sniffing", "[archive]") {
    const std::vector<std::uint8_t> bytes = make_sarc(1, {}, "");
    REQUIRE(Sarc::has_sarc_prefix(bytes));
    REQUIRE_FALSE(Sarc::has_sarc_prefix(std::span<const std::uint8_t>(bytes.data(), 15)));

    std::vector<std::uint8_t> bad = bytes;
    bad[4] = 'X';
    REQUIRE_FALSE(Sarc::has_sarc_prefix(bad));
}

TEST_CASE("SARC tolerates table padding", "[archive]") {
    const std::vector<SarcRec> records = {SarcRec{"a.txt", 0, 1}};
    const std::uint32_t start = payload_start(records, 4);
    const std::vector<std::uint8_t> bytes =
        make_sarc(1, std::vector<SarcRec>{SarcRec{"a.txt", start, 1}}, "X", 4);
    auto parsed = Sarc::parse(bytes);
    REQUIRE(parsed);
    REQUIRE(parsed.value().entries().size() == 1);
    REQUIRE(std::string(parsed.value().entry_data(0).begin(), parsed.value().entry_data(0).end()) ==
            "X");
}

TEST_CASE("SARC rejects truncated containers", "[archive]") {
    auto parsed = Sarc::parse(std::vector<std::uint8_t>(10));
    REQUIRE_FALSE(parsed);
    REQUIRE(parsed.error().code == JCErrorCode::malformed);
    REQUIRE(parsed.error().offset == 0);
}

TEST_CASE("SARC rejects malformed headers, names, offsets and order", "[archive]") {
    SECTION("wrong version prefix") {
        std::vector<std::uint8_t> bytes = make_sarc(1, {}, "");
        push_le32(bytes, 5);
        std::copy(bytes.end() - 4, bytes.end(), bytes.begin());
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("version prefix") != std::string::npos);
    }

    SECTION("bad magic") {
        std::vector<std::uint8_t> bytes = make_sarc(1, {}, "");
        bytes[4] = 'X';
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().offset == 4);
    }

    SECTION("entry table runs past the container") {
        std::vector<std::uint8_t> bytes =
            make_sarc(1, std::vector<SarcRec>{SarcRec{"a", 16, 1}}, "X");
        bytes[12] = 0xFF;
        bytes[13] = 0xFF;
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().offset == 12);
        REQUIRE(parsed.error().reason.find("entry table") != std::string::npos);
    }

    SECTION("non-printable name") {
        std::vector<std::uint8_t> bytes;
        push_le32(bytes, 4);
        push_bytes(bytes, "SARC");
        push_le32(bytes, 1);
        const std::uint32_t table_size = 4 + 3 + 8;
        push_le32(bytes, table_size);
        push_le32(bytes, 3);
        bytes.insert(bytes.end(), {'a', 0x01, 'c'});
        push_le32(bytes, 16 + table_size);
        push_le32(bytes, 1);
        push_bytes(bytes, "Z");
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("printable ASCII") != std::string::npos);
    }

    SECTION("entry runs past the entry table") {
        std::vector<std::uint8_t> bytes;
        push_le32(bytes, 4);
        push_bytes(bytes, "SARC");
        push_le32(bytes, 1);
        push_le32(bytes, 8); // table claims 8 bytes ...
        push_le32(bytes, 5); // ... but the entry needs 17
        push_le32(bytes, 0); // container grows so the table stays in bounds
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("past the entry table") != std::string::npos);
    }

    SECTION("offset points into the header") {
        std::vector<std::uint8_t> bytes;
        push_le32(bytes, 4);
        push_bytes(bytes, "SARC");
        push_le32(bytes, 1);
        const std::uint32_t table_size = 4 + 1 + 8;
        push_le32(bytes, table_size);
        push_le32(bytes, 1);
        push_bytes(bytes, "a");
        push_le32(bytes, 8); // inside the header
        push_le32(bytes, 1);
        push_bytes(bytes, "Z");
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("points into the header") != std::string::npos);
    }

    SECTION("payload runs past the container") {
        std::vector<std::uint8_t> bytes;
        push_le32(bytes, 4);
        push_bytes(bytes, "SARC");
        push_le32(bytes, 1);
        const std::uint32_t table_size = 4 + 1 + 8;
        push_le32(bytes, table_size);
        push_le32(bytes, 1);
        push_bytes(bytes, "a");
        push_le32(bytes, 16 + table_size);
        push_le32(bytes, 0xFFFFFF); // huge size
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("outside the container") != std::string::npos);
    }

    SECTION("offsets must be monotonic") {
        std::vector<std::uint8_t> bytes;
        push_le32(bytes, 4);
        push_bytes(bytes, "SARC");
        push_le32(bytes, 1);
        const std::uint32_t table_size = 2 * (4 + 1 + 8);
        const std::uint32_t data_offset = 16 + table_size;
        push_le32(bytes, table_size);
        push_le32(bytes, 1);
        push_bytes(bytes, "a");
        push_le32(bytes, data_offset + 2);
        push_le32(bytes, 1);
        push_le32(bytes, 1);
        push_bytes(bytes, "b");
        push_le32(bytes, data_offset + 1); // decreasing offset
        push_le32(bytes, 1);
        push_bytes(bytes, "ZZZ");
        auto parsed = Sarc::parse(bytes);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("monotonic") != std::string::npos);
    }
}
