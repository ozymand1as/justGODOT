#include "archive/pc_tab_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

using namespace just_godot;

namespace {

void push_le32(std::vector<std::uint8_t> &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

struct TabRec {
    std::uint32_t id = 0;
    std::uint32_t page = 0;
    std::uint32_t size = 0;
};

std::vector<std::uint8_t> make_tab(std::uint32_t version, std::uint32_t page_size,
                                   std::uint32_t archive_count,
                                   const std::vector<TabRec> &records) {
    std::vector<std::uint8_t> bytes;
    push_le32(bytes, version);
    push_le32(bytes, page_size);
    push_le32(bytes, archive_count);
    for (const TabRec &record : records) {
        push_le32(bytes, record.id);
        push_le32(bytes, record.page);
        push_le32(bytes, record.size);
    }
    return bytes;
}

std::vector<std::uint8_t> valid_tab() {
    return make_tab(3, 0x800, 5,
                    {TabRec{100, 0, 0x100}, TabRec{200, 2, 0x200}, TabRec{300, 5, 0x40}});
}

} // namespace

TEST_CASE("pc.tab parses the shipped header shape and finds records by id", "[archive]") {
    const std::vector<std::uint8_t> bytes = valid_tab();
    auto parsed = PcTab::parse(bytes, "pc.tab");
    REQUIRE(parsed);
    REQUIRE(parsed.value().header().version == 3);
    REQUIRE(parsed.value().header().page_size == 0x800);
    REQUIRE(parsed.value().header().archive_count == 5);
    REQUIRE(parsed.value().records().size() == 3);

    const auto found = parsed.value().find_record(200);
    REQUIRE(found.has_value());
    REQUIRE(found->page == 2);
    REQUIRE(found->size == 0x200);
    REQUIRE_FALSE(parsed.value().find_record(201).has_value());
    REQUIRE_FALSE(parsed.value().find_record(99).has_value());
}

TEST_CASE("pc.tab rejects truncated headers, trailing bytes and bad constants", "[archive]") {
    const std::vector<std::uint8_t> bytes = valid_tab();

    SECTION("header shorter than 12 bytes") {
        auto parsed = PcTab::parse(std::span<const std::uint8_t>(bytes.data(), 11));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().offset == 0);
    }

    SECTION("trailing partial record") {
        std::vector<std::uint8_t> trailing = bytes;
        trailing.push_back(1);
        auto parsed = PcTab::parse(trailing);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().offset == bytes.size());
    }

    SECTION("wrong version") {
        auto parsed = PcTab::parse(make_tab(4, 0x800, 5, {TabRec{1, 0, 1}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().offset == 0);
        REQUIRE(parsed.error().reason.find("version") != std::string::npos);
    }

    SECTION("wrong page size") {
        auto parsed = PcTab::parse(make_tab(3, 0x1000, 5, {TabRec{1, 0, 1}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().offset == 4);
    }

    SECTION("wrong archive count") {
        auto parsed = PcTab::parse(make_tab(3, 0x800, 4, {TabRec{1, 0, 1}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().offset == 8);
    }
}

TEST_CASE("pc.tab rejects duplicate ids, unsorted order and zero sizes", "[archive]") {
    // Shipped pc.tab is strictly ascending by id, so the reader enforces it.
    SECTION("duplicate id") {
        auto parsed = PcTab::parse(make_tab(3, 0x800, 5, {TabRec{10, 0, 1}, TabRec{10, 1, 2}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("duplicate") != std::string::npos);
        REQUIRE(parsed.error().offset == 24);
    }

    SECTION("unsorted ids") {
        auto parsed = PcTab::parse(make_tab(3, 0x800, 5, {TabRec{20, 0, 1}, TabRec{10, 1, 2}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("sorted") != std::string::npos);
    }

    SECTION("zero size") {
        auto parsed = PcTab::parse(make_tab(3, 0x800, 5, {TabRec{10, 0, 0}}));
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().reason.find("zero size") != std::string::npos);
        REQUIRE(parsed.error().offset == 12);
    }
}

TEST_CASE("pc.tab virtual offset is page * page_size in 64 bits", "[archive]") {
    PcTabRecord record;
    record.page = 0xFFFFFFFFU;
    record.size = 1;
    REQUIRE(record.virtual_offset(0x800) == 0x7FFFFFFF800ULL);
}

TEST_CASE("cumulative ARC mapping places records by real file sizes", "[archive]") {
    // pc0.arc is 0x3FFF9000 bytes, not 1 GiB: the mapping must use the
    // cumulative actual sizes, never offset >> 30.
    const std::vector<std::uint64_t> sizes = {0x3FFF9000ULL, 0x1000, 0x1000, 0x1000, 0x1000};
    const std::vector<std::uint8_t> bytes = valid_tab();
    auto parsed = PcTab::parse(bytes);
    REQUIRE(parsed);

    SECTION("record inside pc0") {
        PcTabRecord record;
        record.id = 100;
        record.page = 1; // virtual 0x800
        record.size = 0x100;
        auto mapped = parsed.value().map_record(record, sizes);
        REQUIRE(mapped);
        REQUIRE(mapped.value().archive_index == 0);
        REQUIRE(mapped.value().archive_name == "pc0.arc");
        REQUIRE(mapped.value().file_offset == 0x800);
        REQUIRE(mapped.value().size == 0x100);
        REQUIRE(mapped.value().virtual_offset == 0x800);
        REQUIRE(mapped.value().provenance() == JCProvenance::decoded);
    }

    SECTION("record at offset zero of pc1") {
        PcTabRecord record;
        record.id = 200;
        record.page = static_cast<std::uint32_t>(0x3FFF9000ULL / 0x800);
        record.size = 0x100;
        auto mapped = parsed.value().map_record(record, sizes);
        REQUIRE(mapped);
        REQUIRE(mapped.value().archive_index == 1);
        REQUIRE(mapped.value().archive_name == "pc1.arc");
        REQUIRE(mapped.value().file_offset == 0);
    }

    SECTION("record outside the stream") {
        PcTabRecord record;
        record.id = 300;
        record.page = 0xFFFFF0;
        record.size = 0x100;
        auto mapped = parsed.value().map_record(record, sizes);
        REQUIRE_FALSE(mapped);
        REQUIRE(mapped.error().code == JCErrorCode::out_of_range);
    }

    SECTION("record crossing an ARC boundary") {
        PcTabRecord record;
        record.id = 300;
        record.page = 0x7FFFF; // last page of pc0 when pc0 is 1 GiB-aligned
        record.size = 0x1000;
        // pc0 end is 0x3FFF9000; pick a start strictly inside pc0 that ends past it.
        record.page = static_cast<std::uint32_t>((0x3FFF9000ULL - 0x800) / 0x800);
        record.size = 0x900;
        auto mapped = parsed.value().map_record(record, sizes);
        REQUIRE_FALSE(mapped);
        REQUIRE(mapped.error().code == JCErrorCode::malformed);
        REQUIRE(mapped.error().reason.find("boundary") != std::string::npos);
    }

    SECTION("zero size is rejected at map time") {
        PcTabRecord record;
        record.id = 1;
        record.page = 0;
        record.size = 0;
        auto mapped = parsed.value().map_record(record, sizes);
        REQUIRE_FALSE(mapped);
        REQUIRE(mapped.error().reason.find("zero size") != std::string::npos);
    }

    SECTION("empty archive list is an invalid argument") {
        PcTabRecord record;
        record.id = 1;
        record.page = 0;
        record.size = 1;
        auto mapped = map_pc_tab_record(record, 0x800, {});
        REQUIRE_FALSE(mapped);
        REQUIRE(mapped.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("ArchiveSourceRange describe() shows name, offset and size", "[archive]") {
    ArchiveSourceRange range;
    range.archive_name = "pc1.arc";
    range.file_offset = 0x10;
    range.size = 0x20;
    REQUIRE(range.describe() == "pc1.arc@0x10+0x20");
    REQUIRE(range.file_end() == 0x30);
}
