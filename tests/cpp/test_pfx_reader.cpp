// M8 PFX graph reader tests: synthetic byte fixtures only (CI-safe), plus one
// opt-in corpus gate that skips itself when JC_GAME_ROOT is unset. The corpus
// case verifies the docs/decoding-reference.md section 7.1/section 10 baseline
// over the shipped SARC containers: 12,746 `.pfx` + 774 `.pfs` entries,
// 1,432 unique `.pfx` names, 13,217 parseable files, 385,526 objects and zero
// malformed records. The installation is read-only throughout (bounded reads
// through jc_archive; only counters are retained, never payload bytes).

#include "physics/pfx_reader.hpp"

#include "archive/archive_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

void push_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

std::vector<std::uint8_t> pfx_header(std::uint32_t version = 1, std::uint32_t count = 1) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'P', 'F', 'X', 0});
    push_u32(out, version);
    push_u32(out, count);
    out.insert(out.end(), 56, 0);
    return out;
}

void push_name(std::vector<std::uint8_t> &out, std::uint32_t index, std::string_view name) {
    push_u32(out, kPfxMagicName);
    push_u32(out, 4 + static_cast<std::uint32_t>(name.size()));
    push_u32(out, index);
    out.insert(out.end(), name.begin(), name.end());
    push_u32(out, kPfxMagicNameEnd);
}

void push_data_a(std::vector<std::uint8_t> &out, std::uint32_t object, std::uint32_t parent,
                 std::uint32_t class_index, const std::vector<std::uint8_t> &payload) {
    push_u32(out, kPfxMagicDataA);
    push_u32(out, static_cast<std::uint32_t>(payload.size()));
    push_u32(out, object);
    push_u32(out, parent);
    push_u32(out, class_index);
    out.insert(out.end(), payload.begin(), payload.end());
    push_u32(out, kPfxMagicDataAEnd);
}

void push_data_b(std::vector<std::uint8_t> &out, std::uint32_t object, std::uint32_t class_index,
                 const std::vector<std::uint8_t> &payload) {
    push_u32(out, kPfxMagicDataB);
    push_u32(out, 8 + static_cast<std::uint32_t>(payload.size()));
    push_u32(out, object);
    push_u32(out, class_index);
    out.insert(out.end(), payload.begin(), payload.end());
    push_u32(out, kPfxMagicDataBEnd);
}

std::vector<std::uint8_t> bytes_of(std::initializer_list<std::uint8_t> values) {
    return std::vector<std::uint8_t>(values);
}

// Lowercased ".ext" of a name's basename; backslashes are separators.
std::string lower_extension(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const std::size_t dot = base.find_last_of('.');
    if (dot == std::string_view::npos)
        return {};
    std::string extension;
    for (std::size_t i = dot; i < base.size(); ++i) {
        char character = base[i];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        extension.push_back(character);
    }
    return extension;
}

} // namespace

TEST_CASE("pfx: header words are parsed and unknowns stay raw", "[physics][pfx]") {
    SECTION("valid header with a minimal graph") {
        std::vector<std::uint8_t> bytes = pfx_header(1, 4);
        push_name(bytes, 0, "hkBoxShape");
        push_data_a(bytes, 0, kPfxNoParent, 0, bytes_of({1, 2, 3, 4}));
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.header.version == 1);
        // The count word is preserved raw; its semantics are unpinned.
        REQUIRE(graph.header.count == 4);
        for (std::uint8_t byte : graph.header.reserved)
            REQUIRE(byte == 0);
        REQUIRE(graph.provenance == JCProvenance::decoded);
        REQUIRE(graph.pfx_offset == 0);
        REQUIRE(graph.wrapper.empty());
    }

    SECTION("reserved bytes and the count word are never coerced") {
        std::vector<std::uint8_t> bytes = pfx_header(1, 19);
        bytes[12] = 0xAB; // the unknown first reserved word
        bytes[67] = 0x01; // last reserved byte
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().header.reserved[0] == 0xAB);
        REQUIRE(result.value().header.reserved[55] == 0x01);
        REQUIRE(result.value().header.count == 19);
    }

    SECTION("bad magic is malformed at offset 0") {
        std::vector<std::uint8_t> bytes = pfx_header();
        bytes[0] = 'X';
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 0);
        REQUIRE(result.error().source == "test.pfx");
        REQUIRE(result.error().reason.find("magic") != std::string::npos);
    }

    SECTION("unsupported version is rejected") {
        // The 40 non-SARC version-2 records in the installation carry raw
        // `.hke` XML, not tagged records; the reader rejects them.
        std::vector<std::uint8_t> bytes = pfx_header(2, 1);
        auto result = jc_parse_pfx_graph(bytes, "v2.bin");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::unsupported);
        REQUIRE(result.error().offset == 4);
        REQUIRE(result.error().reason.find("version 2") != std::string::npos);
    }

    SECTION("short input is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        bytes.resize(67);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 0);
        REQUIRE(result.error().reason.find("68-byte header") != std::string::npos);
    }

    SECTION("empty input is malformed") {
        auto result = jc_parse_pfx_graph({}, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("pfx: NAME records parse with index, name and sentinel", "[physics][pfx]") {
    SECTION("name resolves through the table") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 3, "hkTransformShape");
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.names.size() == 4);
        REQUIRE(graph.names[3].has_value());
        REQUIRE(graph.names[3]->index == 3);
        REQUIRE(graph.class_name(3) == "hkTransformShape");
        REQUIRE(graph.class_name(2).empty());
        REQUIRE(graph.class_name(99).empty());
    }

    SECTION("header-only input is a valid empty graph") {
        std::vector<std::uint8_t> bytes = pfx_header();
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().names.empty());
        REQUIRE(result.value().objects.empty());
    }

    SECTION("trailing sentinel mismatch is malformed at the sentinel") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 0, "hkRigidBody");
        bytes.back() ^= 0xFF; // corrupt the DEAD5A33 word
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == bytes.size() - 4);
        REQUIRE(result.error().reason.find("sentinel") != std::string::npos);
    }

    SECTION("truncated NAME record is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 0, "hkRigidBody");
        bytes.resize(bytes.size() - 6);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated") != std::string::npos);
    }

    SECTION("length below 4 is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_u32(bytes, kPfxMagicName);
        push_u32(bytes, 0); // name length would be -4
        push_u32(bytes, 0);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 68 + 4);
    }

    SECTION("oversized name length is rejected before any allocation") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_u32(bytes, kPfxMagicName);
        push_u32(bytes, static_cast<std::uint32_t>(kPfxMaxNameLength + 5));
        push_u32(bytes, 0);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("cap") != std::string::npos);
    }

    SECTION("name index above the cap is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, kPfxMaxNameIndex + 1, "hkBoxShape");
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("index") != std::string::npos);
    }

    SECTION("empty name is accepted verbatim") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 0, "");
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().class_name(0) == "");
    }

    SECTION("duplicate name indices keep the first declaration") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 0, "first");
        push_name(bytes, 0, "second");
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().class_name(0) == "first");
    }

    SECTION("sparse name indices leave undeclared slots empty") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 0, "zero");
        push_name(bytes, 5, "five");
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.names.size() == 6);
        REQUIRE(graph.class_name(0) == "zero");
        REQUIRE(graph.class_name(5) == "five");
        for (std::size_t index = 1; index <= 4; ++index) {
            REQUIRE_FALSE(graph.names[index].has_value());
            REQUIRE(graph.class_name(static_cast<std::uint32_t>(index)).empty());
        }
    }
}

TEST_CASE("pfx: DATA-A records carry object, parent, class and payload", "[physics][pfx]") {
    SECTION("full record parses") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 1, "hkBoxShape");
        const std::size_t data_record_offset = bytes.size();
        const std::vector<std::uint8_t> payload = bytes_of({0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4});
        push_data_a(bytes, 12, 7, 1, payload);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.objects.size() == 1);
        const PfxObject &object = graph.objects[0];
        REQUIRE(object.object_index == 12);
        REQUIRE(object.class_index == 1);
        REQUIRE(object.class_name == "hkBoxShape");
        REQUIRE_FALSE(object.is_data_b);
        REQUIRE(object.parent.has_value());
        REQUIRE(*object.parent == 7);
        REQUIRE(object.payload.size() == 8);
        REQUIRE(std::vector<std::uint8_t>(object.payload.begin(), object.payload.end()) == payload);
        // The payload span points into the graph-owned source copy.
        REQUIRE(object.payload.data() >= graph.source_bytes.data());
        REQUIRE(object.payload.data() + object.payload.size() <=
                graph.source_bytes.data() + graph.source_bytes.size());
        REQUIRE(object.record_offset == data_record_offset);
        REQUIRE(graph.find_object(12) == &object);
        REQUIRE(graph.find_object(99) == nullptr);
    }

    SECTION("parent 0xFFFFFFFF is preserved as authored") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_a(bytes, 2, kPfxNoParent, 0, bytes_of({9}));
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().objects[0].parent.has_value());
        REQUIRE(*result.value().objects[0].parent == kPfxNoParent);
    }

    SECTION("undeclared class index keeps the object with an empty class name") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_a(bytes, 0, kPfxNoParent, 42, bytes_of({1}));
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        REQUIRE(result.value().objects.size() == 1);
        REQUIRE(result.value().objects[0].class_name.empty());
    }

    SECTION("truncated payload is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_a(bytes, 0, kPfxNoParent, 0, bytes_of({1, 2, 3, 4, 5, 6, 7, 8}));
        bytes.resize(bytes.size() - 5); // cut payload + sentinel
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated") != std::string::npos);
    }

    SECTION("trailing sentinel mismatch is malformed at the sentinel") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_a(bytes, 0, kPfxNoParent, 0, bytes_of({1, 2, 3, 4}));
        bytes.back() ^= 0x01; // corrupt the DEAD0BEC word
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == bytes.size() - 4);
        REQUIRE(result.error().reason.find("sentinel") != std::string::npos);
    }

    SECTION("oversized payload length is rejected before any allocation") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_u32(bytes, kPfxMagicDataA);
        push_u32(bytes, static_cast<std::uint32_t>(kPfxMaxPayloadBytes + 1));
        push_u32(bytes, 0);            // object
        push_u32(bytes, kPfxNoParent); // parent
        push_u32(bytes, 0);            // class
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("cap") != std::string::npos);
    }
}

TEST_CASE("pfx: DATA-B records carry object, class and an 8-byte-header length", "[physics][pfx]") {
    SECTION("len = 8 + payload parses") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_name(bytes, 2, "moppcode");
        const std::vector<std::uint8_t> payload(66, 0x42);
        push_data_b(bytes, 8, 2, payload);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.objects.size() == 1);
        const PfxObject &object = graph.objects[0];
        REQUIRE(object.is_data_b);
        REQUIRE(object.object_index == 8);
        REQUIRE(object.class_name == "moppcode");
        REQUIRE_FALSE(object.parent.has_value()); // DATA-B has no parent field
        REQUIRE(object.payload.size() == 66);
        REQUIRE(object.payload[0] == 0x42);
        REQUIRE(graph.find_object(8) == &object);
    }

    SECTION("length below 8 is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_u32(bytes, kPfxMagicDataB);
        push_u32(bytes, 4); // payload would be negative
        push_u32(bytes, 0);
        push_u32(bytes, 0);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 68 + 4);
    }

    SECTION("trailing sentinel mismatch is malformed at the sentinel") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_b(bytes, 0, 0, bytes_of({7, 7}));
        bytes[bytes.size() - 2] ^= 0xFF; // corrupt the DEADC0C3 word
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == bytes.size() - 4);
    }

    SECTION("truncated record is malformed") {
        std::vector<std::uint8_t> bytes = pfx_header();
        push_data_b(bytes, 0, 0, std::vector<std::uint8_t>(100, 0x11));
        bytes.resize(bytes.size() - 40);
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated") != std::string::npos);
    }
}

TEST_CASE("pfx: records are contiguous and EOF padding is zero bytes", "[physics][pfx]") {
    // Kitchen-sink graph mirroring the shipped layout: names and data records
    // interleaved in one stream, no inter-record padding.
    std::vector<std::uint8_t> bytes = pfx_header(1, 9);
    push_name(bytes, 0, "unnamed_288a9260");
    push_name(bytes, 1, "hkBoxShape");
    push_data_a(bytes, 0, kPfxNoParent, 1, std::vector<std::uint8_t>(32, 0x05));
    push_name(bytes, 3, "hkTransformShape");
    push_data_a(bytes, 2, 0, 3, std::vector<std::uint8_t>(80, 0x06));
    push_data_b(bytes, 8, 1, std::vector<std::uint8_t>(66, 0x07));
    push_name(bytes, 9, "moppcode");

    SECTION("mixed record order parses") {
        auto result = jc_parse_pfx_graph(bytes, "test.pfx");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.objects.size() == 3);
        REQUIRE(graph.objects[0].class_name == "hkBoxShape");
        REQUIRE(graph.objects[1].class_name == "hkTransformShape");
        REQUIRE(graph.objects[2].is_data_b);
        REQUIRE(graph.class_name(9) == "moppcode");
        // Payloads keep their exact bytes in a contiguous stream.
        REQUIRE(graph.objects[1].payload.size() == 80);
        REQUIRE(graph.objects[1].payload[0] == 0x06);
    }

    SECTION("1..3 trailing zero bytes are accepted") {
        for (std::size_t pad = 1; pad <= 3; ++pad) {
            std::vector<std::uint8_t> padded = bytes;
            padded.insert(padded.end(), pad, 0);
            auto result = jc_parse_pfx_graph(padded, "test.pfx");
            REQUIRE(result);
            REQUIRE(result.value().objects.size() == 3);
        }
    }

    SECTION("non-zero tail byte is malformed") {
        std::vector<std::uint8_t> padded = bytes;
        padded.push_back(0x01);
        auto result = jc_parse_pfx_graph(padded, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == bytes.size());
        REQUIRE(result.error().reason.find("tail") != std::string::npos);
    }

    SECTION("short non-zero tail is malformed") {
        std::vector<std::uint8_t> padded = bytes;
        padded.insert(padded.end(), {0x00, 0x01});
        auto result = jc_parse_pfx_graph(padded, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("unknown record tag is malformed at the tag") {
        std::vector<std::uint8_t> bytes2 = pfx_header();
        push_u32(bytes2, 0x12345678);
        auto result = jc_parse_pfx_graph(bytes2, "test.pfx");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 68);
        REQUIRE(result.error().reason.find("unknown") != std::string::npos);
    }
}

TEST_CASE("pfx: .pfs entries carry a 64-byte wrapper before the PFX", "[physics][pfx]") {
    std::vector<std::uint8_t> inner = pfx_header();
    push_name(inner, 0, "hkRigidBody");
    push_data_a(inner, 0, kPfxNoParent, 0, std::vector<std::uint8_t>(192, 0x03));

    SECTION("wrapper + embedded PFX parses with the wrapper preserved") {
        std::vector<std::uint8_t> entry;
        // A 64-byte wrapper (a 4x4 matrix in the shipped probes); the reader
        // treats it as opaque bytes and preserves them verbatim.
        std::vector<std::uint8_t> matrix(64, 0);
        matrix[3] = 0x3F;
        matrix[2] = 0x80; // 1.0f as the first little-endian word
        entry.insert(entry.end(), matrix.begin(), matrix.end());
        REQUIRE(entry.size() == kPfxPfsWrapperSize);
        entry.insert(entry.end(), inner.begin(), inner.end());
        auto result = jc_parse_pfx_entry(entry, "sp_gen_camp2.pfs");
        REQUIRE(result);
        const PfxGraph &graph = result.value();
        REQUIRE(graph.pfx_offset == kPfxPfsWrapperSize);
        REQUIRE(graph.wrapper.size() == kPfxPfsWrapperSize);
        REQUIRE(std::vector<std::uint8_t>(graph.wrapper.begin(), graph.wrapper.end()) == matrix);
        REQUIRE(graph.objects.size() == 1);
        REQUIRE(graph.objects[0].class_name == "hkRigidBody");
        // Error offsets inside the embedded PFX stay absolute in the entry:
        // corrupting the version word at entry offset 64 + 4 reports the
        // unsupported version instead of misparsing the wrapped payload.
        std::vector<std::uint8_t> broken = entry;
        broken[kPfxPfsWrapperSize + 4] ^= 0xFF;
        auto broken_result = jc_parse_pfx_entry(broken, "sp_gen_camp2.pfs");
        REQUIRE_FALSE(broken_result);
        REQUIRE(broken_result.error().code == JCErrorCode::unsupported);
        REQUIRE(broken_result.error().offset == kPfxPfsWrapperSize + 4);
    }

    SECTION("direct .pfx parses through the entry parser") {
        auto result = jc_parse_pfx_entry(inner, "oil_barrel.pfx");
        REQUIRE(result);
        REQUIRE(result.value().pfx_offset == 0);
        REQUIRE(result.value().wrapper.empty());
        REQUIRE(result.value().objects.size() == 1);
    }

    SECTION("PFX at any other offset is not guessed") {
        std::vector<std::uint8_t> entry(kPfxPfsWrapperSize + 4, 0x2A);
        entry.insert(entry.end(), inner.begin(), inner.end());
        // Wrapper is 68 bytes here, not 64: the strict rule rejects it.
        auto result = jc_parse_pfx_entry(entry, "odd.pfs");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("no PFX magic") != std::string::npos);
    }

    SECTION("bare 64-byte matrix .pfs has no PFX payload") {
        std::vector<std::uint8_t> entry(64, 0x00);
        entry[0] = 0x3F;
        auto result = jc_parse_pfx_entry(entry, "a1m2_mission.pfs");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 0);
        REQUIRE(result.error().reason.find("no PFX magic") != std::string::npos);
    }

    SECTION("the graph parser rejects a wrapped payload") {
        std::vector<std::uint8_t> entry(kPfxPfsWrapperSize, 0);
        entry.insert(entry.end(), inner.begin(), inner.end());
        auto result = jc_parse_pfx_graph(entry, "wrapped.pfs");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("pfx: objects enumerate by class name", "[physics][pfx]") {
    std::vector<std::uint8_t> bytes = pfx_header();
    push_name(bytes, 0, "hkBoxShape");
    push_name(bytes, 1, "hkRigidBody");
    push_data_a(bytes, 0, kPfxNoParent, 0, bytes_of({1}));
    push_data_a(bytes, 2, 0, 1, bytes_of({2}));
    push_data_b(bytes, 4, 0, bytes_of({3}));
    push_data_a(bytes, 6, 2, 1, bytes_of({4}));
    auto result = jc_parse_pfx_graph(bytes, "test.pfx");
    REQUIRE(result);
    const PfxGraph &graph = result.value();

    const auto boxes = jc_pfx_objects_by_class(graph, "hkBoxShape");
    REQUIRE(boxes.size() == 2);
    REQUIRE(boxes[0] == 0);
    REQUIRE(boxes[1] == 2);
    REQUIRE(graph.objects[boxes[0]].object_index == 0);
    // The second hkBoxShape match is the DATA-B object (record position 2).
    REQUIRE(graph.objects[boxes[1]].is_data_b);

    const auto bodies = jc_pfx_objects_by_class(graph, "hkRigidBody");
    REQUIRE(bodies.size() == 2);
    REQUIRE(graph.objects[bodies[0]].object_index == 2);
    REQUIRE(graph.objects[bodies[1]].object_index == 6);

    REQUIRE(jc_pfx_objects_by_class(graph, "hkNothing").empty());
    // Parent indices resolve through the object table.
    REQUIRE(graph.objects[bodies[0]].parent.has_value());
    REQUIRE(*graph.objects[bodies[0]].parent == 0);
    REQUIRE(graph.find_object(*graph.objects[bodies[0]].parent)->object_index == 0);
}

TEST_CASE("pfx: array views bounds-check count before touching elements", "[physics][pfx]") {
    SECTION("valid header with inline elements") {
        // [stale pointer, count=2, capacity=4] followed by two 16-byte vec4s.
        std::vector<std::uint8_t> payload;
        push_u32(payload, 0x6B1931C0); // stale authoring-host pointer
        push_u32(payload, 2);          // count
        push_u32(payload, 4);          // capacity
        for (int element = 0; element < 2; ++element) {
            for (int i = 0; i < 4; ++i)
                push_u32(payload, static_cast<std::uint32_t>(element * 4 + i));
        }
        auto view = jc_pfx_array_view(payload, 0, 16);
        REQUIRE(view);
        REQUIRE(view.value().stale_pointer == 0x6B1931C0u); // preserved, ignored
        REQUIRE(view.value().count == 2);
        REQUIRE(view.value().capacity == 4);
        REQUIRE(view.value().elements.size() == 32);
        REQUIRE(view.value().inline_tail.size() == 32);
        REQUIRE(view.value().elements[0] == 0);
        REQUIRE(view.value().elements[28] == 7); // little-endian u32 #7 starts at byte 28
    }

    SECTION("header at a non-zero offset reads the tail after it") {
        std::vector<std::uint8_t> payload(12, 0xFF); // fixed part before the header
        push_u32(payload, 0x68B2C740);
        push_u32(payload, 1);
        push_u32(payload, 8);
        push_u32(payload, 0x11223344);
        auto view = jc_pfx_array_view(payload, 12, 4);
        REQUIRE(view);
        REQUIRE(view.value().count == 1);
        REQUIRE(view.value().capacity == 8);
        REQUIRE(view.value().elements.size() == 4);
        REQUIRE(view.value().elements[0] == 0x44);
        REQUIRE(view.value().inline_tail.size() == 4);
    }

    SECTION("oversized count is rejected, never read out of bounds") {
        std::vector<std::uint8_t> payload;
        push_u32(payload, 0x6B1931C0);
        push_u32(payload, 1000); // claims 1000 elements
        push_u32(payload, 1000);
        push_u32(payload, 1); // only one 4-byte element follows
        auto view = jc_pfx_array_view(payload, 0, 4);
        REQUIRE_FALSE(view);
        REQUIRE(view.error().code == JCErrorCode::out_of_range);
        REQUIRE(view.error().reason.find("count 1000") != std::string::npos);
    }

    SECTION("count zero is valid with an empty element span") {
        std::vector<std::uint8_t> payload;
        push_u32(payload, 0);
        push_u32(payload, 0);
        push_u32(payload, 0);
        auto view = jc_pfx_array_view(payload, 0, 16);
        REQUIRE(view);
        REQUIRE(view.value().elements.empty());
    }

    SECTION("capacity below count is preserved raw, not rejected") {
        std::vector<std::uint8_t> payload;
        push_u32(payload, 0);
        push_u32(payload, 4); // count
        push_u32(payload, 2); // capacity < count: shipped words stay raw
        payload.insert(payload.end(), 16, 0x5A);
        auto view = jc_pfx_array_view(payload, 0, 4);
        REQUIRE(view);
        REQUIRE(view.value().capacity == 2);
        REQUIRE(view.value().elements.size() == 16);
    }

    SECTION("header past the payload is out_of_range") {
        std::vector<std::uint8_t> payload(8, 0);
        auto view = jc_pfx_array_view(payload, 4, 4);
        REQUIRE_FALSE(view);
        REQUIRE(view.error().code == JCErrorCode::out_of_range);
    }

    SECTION("zero element size is invalid_argument") {
        std::vector<std::uint8_t> payload(16, 0);
        auto view = jc_pfx_array_view(payload, 0, 0);
        REQUIRE_FALSE(view);
        REQUIRE(view.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("corpus: PFX gate parses every shipped .pfx/.pfs when JC_GAME_ROOT is set",
          "[physics][corpus]") {
    // Reference baseline: docs/decoding-reference.md section 7.1 and section
    // 10 ("Deep PFX inventory: 13,217 .pfx/.pfs, 385,526 objects, zero
    // malformed") plus the section 1.2 SARC name census. The 302 size-0
    // `.pfx` entries and the one bare 64-byte matrix `.pfs` (a1m2_mission.pfs)
    // are the shipped specials outside the 13,217 parseable files.
    constexpr std::uint64_t kReferencePfxEntries = 12746;
    constexpr std::uint64_t kReferencePfsEntries = 774;
    constexpr std::uint64_t kReferenceUniquePfxNames = 1432;
    constexpr std::uint64_t kReferenceParsedFiles = 13217;
    constexpr std::uint64_t kReferenceObjects = 385526;
    constexpr std::uint64_t kReferenceEmpty = 302;
    constexpr std::uint64_t kReferenceBareMatrix = 1;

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

    std::uint64_t pfx_total = 0;
    std::uint64_t pfs_total = 0;
    std::uint64_t empty_entries = 0;
    std::uint64_t bare_matrix = 0;
    std::uint64_t parsed_files = 0;
    std::uint64_t malformed = 0;
    std::uint64_t total_objects = 0;
    std::uint64_t data_a_objects = 0;
    std::uint64_t data_b_objects = 0;
    std::set<std::string> unique_pfx_names;
    std::vector<std::string> first_failures;

    std::uint64_t non_sarc_records = 0;
    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value()) {
            // Top-level records carry no names; .pfx/.pfs live in SARC
            // containers. (The installation also carries 40 non-SARC records
            // whose "PFX\0" header is version 2 and wraps raw `.hke` XML —
            // outside this gate's scope and rejected by the version pin.)
            ++non_sarc_records;
            continue;
        }
        auto sarc = reader.value().read_sarc(record);
        REQUIRE(sarc);
        for (const SarcEntry &entry : sarc.value().entries()) {
            const std::string extension = lower_extension(entry.name);
            if (extension != ".pfx" && extension != ".pfs")
                continue;
            if (extension == ".pfx") {
                ++pfx_total;
                std::string base = entry.name;
                const std::size_t slash = base.find_last_of("/\\");
                base = slash == std::string::npos ? base : base.substr(slash + 1);
                for (char &character : base) {
                    if (character >= 'A' && character <= 'Z')
                        character = static_cast<char>(character - 'A' + 'a');
                }
                unique_pfx_names.insert(base);
            } else {
                ++pfs_total;
            }
            if (entry.size == 0) {
                ++empty_entries;
                continue;
            }
            const std::span<const std::uint8_t> payload = sarc.value().entry_data(entry.index);
            const std::string source = "sarc:" + std::to_string(record.id) + "/" + entry.name;
            auto graph = jc_parse_pfx_entry(payload, source);
            if (!graph) {
                // The bare-matrix .pfs ships without any PFX payload; it is a
                // known special, not a malformed record.
                if (graph.error().reason.find("no PFX magic") != std::string::npos) {
                    ++bare_matrix;
                } else {
                    ++malformed;
                    if (first_failures.size() < 8)
                        first_failures.push_back(source + ": " + graph.error().format());
                }
                continue;
            }
            ++parsed_files;
            total_objects += graph.value().objects.size();
            for (const PfxObject &object : graph.value().objects) {
                if (object.is_data_b)
                    ++data_b_objects;
                else
                    ++data_a_objects;
            }
        }
    }

    INFO("non-SARC records skipped: " << non_sarc_records);
    INFO("pfx entries: " << pfx_total << " (unique names " << unique_pfx_names.size() << ")");
    INFO("pfs entries: " << pfs_total);
    INFO("specials: empty " << empty_entries << ", bare matrix " << bare_matrix);
    INFO("parsed files: " << parsed_files);
    INFO("objects: " << total_objects << " (DATA-A " << data_a_objects << ", DATA-B "
                     << data_b_objects << ")");
    INFO("malformed: " << malformed);
    for (const std::string &failure : first_failures)
        INFO("failure: " << failure);

    REQUIRE(malformed == 0);
    REQUIRE(parsed_files == kReferenceParsedFiles);
    REQUIRE(total_objects == kReferenceObjects);
    REQUIRE(pfx_total == kReferencePfxEntries);
    REQUIRE(pfs_total == kReferencePfsEntries);
    REQUIRE(unique_pfx_names.size() == kReferenceUniquePfxNames);
    REQUIRE(empty_entries == kReferenceEmpty);
    REQUIRE(bare_matrix == kReferenceBareMatrix);
    // DATA-B objects are the MOPP code objects (docs section 10: 3,629).
    REQUIRE(data_b_objects == 3629);
}
