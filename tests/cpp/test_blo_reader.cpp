// `.blo` world-instance and `.cgd` placement reader tests: synthetic byte
// fixtures only, so the suite is CI-safe without the original installation.
// Fixture layouts follow docs/decoding-reference.md section 2.5 (and the Raw
// Property variant table of section 1.3 used by the damageable scan). The
// optional full-corpus check is an opt-in TEST_CASE at the bottom that skips
// itself when JC_GAME_ROOT is unset.
#include "archive/archive_reader.hpp"
#include "assets/blo_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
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

// The 5-byte transform marker (Matrix4x3 id 0x0acaeff1 + variant type 8).
void put_marker(Bytes &out) {
    put_u8(out, 0xb1);
    put_u8(out, 0xef);
    put_u8(out, 0xca);
    put_u8(out, 0x0a);
    put_u8(out, 0x08);
}

// Marker + 12 floats: row-major basis[9] then translation[3].
void put_transform(Bytes &out, const std::array<float, 9> &basis,
                   const std::array<float, 3> &translation) {
    put_marker(out);
    for (float value : basis)
        put_f32(out, value);
    for (float value : translation)
        put_f32(out, value);
}

// A top-level record: tag + instance_id + node tag + flags + transform + prop.
// When this is the first thing written, its first nine bytes double as the
// file header (tag + header_hash == instance_id), matching shipped files.
void put_top_level(Bytes &out, std::uint32_t instance_id, std::uint16_t flags,
                   const std::array<float, 9> &basis, const std::array<float, 3> &translation,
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
    put_u16(out, flags);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// A nested record with the common/province prefix: node tag + flags + child
// tag + before-marker tag (01 01 00 00 00 common, 01 00 00 00 00 province) +
// transform + property.
void put_nested(Bytes &out, std::uint16_t flags, std::uint32_t child_tag,
                std::span<const std::uint8_t> before_marker, const std::array<float, 9> &basis,
                const std::array<float, 3> &translation, std::span<const std::uint8_t> property) {
    put_u8(out, 0x01);
    put_u8(out, 0x05);
    put_u8(out, 0x00);
    put_u16(out, flags);
    put_u32(out, child_tag);
    put_raw(out, before_marker);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// The named-child nested spelling: 01 00 00 00 00 + child tag + 01 00 00 00 00
// + transform + property (no flags field).
void put_named_child(Bytes &out, std::uint32_t child_tag, const std::array<float, 9> &basis,
                     const std::array<float, 3> &translation,
                     std::span<const std::uint8_t> property) {
    put_u8(out, 0x01);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_u32(out, child_tag);
    put_u8(out, 0x01);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_u8(out, 0x00);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// String form 1: 03 <u16 len> <text>.
void put_string_form1(Bytes &out, std::string_view text) {
    put_u8(out, 0x03);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// String form 2: 01 03 00 <u16 len> <text>.
void put_string_form2(Bytes &out, std::string_view text) {
    put_u8(out, 0x01);
    put_u8(out, 0x03);
    put_u8(out, 0x00);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// The instance-tree terminator: 01 03 00 04 00 "inst".
void put_inst_terminator(Bytes &out) {
    put_string_form2(out, "inst");
}

// A flat hashed variant: <u32 id><u8 variant type><payload>.
void put_variant_header(Bytes &out, std::uint32_t id, std::uint8_t type) {
    put_u32(out, id);
    put_u8(out, type);
}
void put_variant_string(Bytes &out, std::uint32_t id, std::string_view text) {
    put_variant_header(out, id, 3);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}
void put_variant_integer(Bytes &out, std::uint32_t id, std::int32_t value) {
    put_variant_header(out, id, 1);
    put_u32(out, static_cast<std::uint32_t>(value));
}

// Damageable variant ids (docs/decoding-reference.md section 2.5).
constexpr std::uint32_t kClass = 0xef911d14u;
constexpr std::uint32_t kDisplayName = 0xb8fbd88eu;
constexpr std::uint32_t kLod = 0xea402acfu;
constexpr std::uint32_t kDestroyedLod = 0xd221db60u;
constexpr std::uint32_t kDeath = 0x0de66400u;
constexpr std::uint32_t kEnable = 0xb701bfeau;
constexpr std::uint32_t kHealth = 0x8c15bd26u;
constexpr std::uint32_t kHealthMirror = 0xfdd85bfau;

std::array<float, 9> identity_basis() {
    return {1, 0, 0, 0, 1, 0, 0, 0, 1};
}

} // namespace

TEST_CASE("blo: file header and a single top-level record decode exactly") {
    Bytes file;
    put_top_level(file, 0x11223344u, 0x000cu, identity_basis(), {10.0f, 20.0f, 30.0f}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.provenance == JCProvenance::decoded);
    REQUIRE(blo.header_hash == 0x11223344u); // overlaps the first record's instance id
    REQUIRE(blo.top_level_count == 1);
    REQUIRE(blo.nested_count == 0);
    REQUIRE(blo.unclassified_count == 0);
    REQUIRE(blo.records.size() == 1);
    const BloRecord &record = blo.records[0];
    REQUIRE(record.kind == BloRecordKind::TopLevel);
    REQUIRE(record.instance_id == 0x11223344u);
    REQUIRE(record.flags == 0x000cu);
    REQUIRE(record.record_offset == 0);
    REQUIRE(record.marker_offset == 14);
    REQUIRE_FALSE(record.damageable.has_value());
}

TEST_CASE("blo: basis and translation are extracted row-major and raw") {
    Bytes file;
    const std::array<float, 9> basis = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const std::array<float, 3> translation = {10, 11, 12};
    put_top_level(file, 1, 0, basis, translation, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloTransform &transform = result.value().records[0].transform;
    for (std::size_t i = 0; i < 9; ++i)
        REQUIRE(transform.basis[i] == static_cast<float>(i + 1));
    REQUIRE(transform.translation[0] == 10.0f);
    REQUIRE(transform.translation[1] == 11.0f);
    REQUIRE(transform.translation[2] == 12.0f);
}

TEST_CASE("blo: multiple top-level records keep file order and disjoint spans") {
    Bytes file;
    put_top_level(file, 100, 0x0001, identity_basis(), {1, 0, 0}, {});
    put_top_level(file, 200, 0x0002, identity_basis(), {0, 2, 0}, {});
    put_top_level(file, 300, 0x0003, identity_basis(), {0, 0, 3}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.records.size() == 3);
    REQUIRE(blo.top_level_count == 3);
    REQUIRE(blo.records[0].instance_id == 100);
    REQUIRE(blo.records[1].instance_id == 200);
    REQUIRE(blo.records[2].instance_id == 300);
    // Spans are contiguous and ordered: each record ends where the next starts.
    REQUIRE(blo.records[0].span_end == blo.records[1].record_offset);
    REQUIRE(blo.records[1].span_end == blo.records[2].record_offset);
    REQUIRE(blo.records[2].span_end == file.size());
}

TEST_CASE("blo: nested record with the common prefix is decoded, not composed") {
    Bytes file;
    const std::array<std::uint8_t, 5> common = {0x01, 0x01, 0x00, 0x00, 0x00};
    put_top_level(file, 1, 0x0001, identity_basis(), {0, 0, 0}, {});
    put_nested(file, 0x0021, 0x05d434b9u, common, identity_basis(), {5, 5, 5}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.records.size() == 2);
    REQUIRE(blo.top_level_count == 1);
    REQUIRE(blo.nested_count == 1);
    const BloRecord &nested = blo.records[1];
    REQUIRE(nested.kind == BloRecordKind::Nested);
    REQUIRE(nested.instance_id == 0); // nested records omit the instance-id header
    REQUIRE(nested.flags == 0x0021);
    REQUIRE(nested.transform.translation[0] == 5.0f);
}

TEST_CASE("blo: province nested prefix (01 00 00 00 00 before marker) is recognised") {
    Bytes file;
    const std::array<std::uint8_t, 5> province = {0x01, 0x00, 0x00, 0x00, 0x00};
    // A nested-only file: the file header is written separately, then the child.
    put_u8(file, 0x01);
    put_u8(file, 0x04);
    put_u8(file, 0x00);
    put_u8(file, 0x01);
    put_u8(file, 0x00);
    put_u32(file, 0xfeedfaceu);
    put_nested(file, 0x0007, 0x06c5cff5u, province, identity_basis(), {1, 2, 3}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.header_hash == 0xfeedfaceu);
    REQUIRE(blo.top_level_count == 0);
    REQUIRE(blo.nested_count == 1);
    REQUIRE(blo.records.size() == 1);
    REQUIRE(blo.records[0].kind == BloRecordKind::Nested);
    REQUIRE(blo.records[0].flags == 0x0007);
}

TEST_CASE("blo: named-child nested spelling is recognised") {
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, {});
    put_named_child(file, 0x04b5abafu, identity_basis(), {7, 8, 9}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.records.size() == 2);
    REQUIRE(blo.records[1].kind == BloRecordKind::Nested);
    REQUIRE(blo.records[1].transform.translation[1] == 8.0f);
}

TEST_CASE("blo: string form 1 (03 u16 text) yields .lod and .pfx references") {
    Bytes property;
    put_string_form1(property, "models\\foo_bar.lod");
    put_string_form1(property, "models\\foo_bar.pfx");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.lod_references.size() == 1);
    REQUIRE(record.lod_references[0] == "models\\foo_bar.lod");
    REQUIRE(record.effect_references.size() == 1);
    REQUIRE(record.effect_references[0] == "models\\foo_bar.pfx");
}

TEST_CASE("blo: string form 2 (01 03 00 u16 text) yields .lod references") {
    Bytes property;
    put_string_form2(property, "weapons\\weap_040.lod");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.lod_references.size() == 1);
    REQUIRE(record.lod_references[0] == "weapons\\weap_040.lod");
}

TEST_CASE("blo: the inst terminator is not mistaken for a .lod/.pfx reference") {
    Bytes property;
    put_string_form1(property, "a.lod");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.lod_references.size() == 1); // only "a.lod", not "inst"
    REQUIRE(record.lod_references[0] == "a.lod");
    REQUIRE(record.effect_references.empty());
}

TEST_CASE("blo: duplicate .lod references are de-duplicated in file order") {
    Bytes property;
    put_string_form1(property, "same.lod");
    put_string_form1(property, "other.lod");
    put_string_form1(property, "same.lod");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.lod_references.size() == 2);
    REQUIRE(record.lod_references[0] == "same.lod");
    REQUIRE(record.lod_references[1] == "other.lod");
}

TEST_CASE("blo: whole-span scan finds .lod strings across the property region") {
    // Strings are spread through the property span (early, interleaved with an
    // unrelated variant, and last) to prove the scan covers the whole span.
    Bytes property;
    put_string_form1(property, "early.lod");
    put_variant_integer(property, 0x12345678u, 42); // unrelated hashed variant
    put_string_form1(property, "middle.lod");
    put_string_form1(property, "late.pfx");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.lod_references.size() == 2);
    REQUIRE(record.lod_references[0] == "early.lod");
    REQUIRE(record.lod_references[1] == "middle.lod");
    REQUIRE(record.effect_references.size() == 1);
    REQUIRE(record.effect_references[0] == "late.pfx");
}

TEST_CASE("blo: unclassified markers are excluded by default and preserved") {
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, {});
    // A transform marker with no recognised header before it: 16 opaque bytes
    // (a matrix, as observed in shipped files) then the marker.
    for (int i = 0; i < 16; ++i)
        put_u8(file, static_cast<std::uint8_t>(0xa0 + i));
    put_marker(file);
    for (int i = 0; i < 12; ++i)
        put_f32(file, i == 0 || i == 4 || i == 8 ? 1.0f : 0.0f);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.records.size() == 1); // only the top-level record
    REQUIRE(blo.unclassified_count == 1);
    REQUIRE(blo.unclassified.size() == 1);
    REQUIRE(blo.unclassified[0].marker_offset == 14 + 53 + 16);
}

TEST_CASE("blo: include_unclassified adds the marker as a record") {
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, {});
    for (int i = 0; i < 16; ++i)
        put_u8(file, static_cast<std::uint8_t>(0xa0 + i));
    put_marker(file);
    for (int i = 0; i < 12; ++i)
        put_f32(file, i == 0 || i == 4 || i == 8 ? 1.0f : 0.0f);
    BloParseOptions options;
    options.include_unclassified = true;
    auto result = jc_parse_blo(file, "synthetic", options);
    REQUIRE(result);
    const BloFile &blo = result.value();
    REQUIRE(blo.records.size() == 2);
    REQUIRE(blo.records[1].kind == BloRecordKind::Unclassified);
}

TEST_CASE("blo: damageable retention decodes every CDamageableObject field") {
    Bytes property;
    put_variant_string(property, kClass, "CDamageableObject");
    put_variant_string(property, kDisplayName, "Damageable_Barrel");
    put_variant_string(property, kLod, "building_blocks\\oil_barrel_red.lod");
    put_variant_string(property, kDestroyedLod, "building_blocks\\oil_barrel_red_d.lod");
    put_variant_string(property, kDeath, "token_a token_b");
    put_variant_string(property, kEnable, "enable_one");
    put_variant_integer(property, kHealth, 100);
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.damageable.has_value());
    const BloDamageable &damageable = *record.damageable;
    REQUIRE(damageable.class_name == "CDamageableObject");
    REQUIRE(damageable.display_name == "Damageable_Barrel");
    REQUIRE(damageable.lod_reference == "building_blocks\\oil_barrel_red.lod");
    REQUIRE(damageable.destroyed_lod_reference == "building_blocks\\oil_barrel_red_d.lod");
    REQUIRE(damageable.death_tokens == std::vector<std::string>{"token_a", "token_b"});
    REQUIRE(damageable.enable_tokens == std::vector<std::string>{"enable_one"});
    REQUIRE(damageable.health == 100);
    REQUIRE(damageable.health_decoded);
}

TEST_CASE("blo: mirrored health is the fallback when direct health is absent") {
    Bytes property;
    put_variant_string(property, kClass, "CDamageableObject");
    put_variant_integer(property, kHealthMirror, 250);
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloDamageable &damageable = *result.value().records[0].damageable;
    REQUIRE(damageable.health == 250);
    REQUIRE(damageable.health_decoded);
}

TEST_CASE("blo: a non-damageable class leaves damageable empty") {
    Bytes property;
    put_variant_string(property, kClass, "CStaticObject");
    put_variant_string(property, kDisplayName, "Wall");
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    REQUIRE_FALSE(result.value().records[0].damageable.has_value());
}

TEST_CASE("blo: malformed damageable sequence abandons retention without failing the scene") {
    Bytes property;
    put_variant_string(property, kClass, "CDamageableObject");
    put_variant_string(property, kDisplayName, "Barrel");
    // A malformed variant: unknown type 99 must abandon the optional scan.
    put_variant_header(property, 0xdeadbeefu, 99);
    put_u8(property, 0x00);
    put_inst_terminator(property);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);                                                 // the scene still parses
    REQUIRE_FALSE(result.value().records[0].damageable.has_value()); // retention abandoned
}

TEST_CASE("blo: property bytes after the transform are preserved raw") {
    Bytes property;
    property.push_back(0xde);
    property.push_back(0xad);
    property.push_back(0xbe);
    property.push_back(0xef);
    Bytes file;
    put_top_level(file, 1, 0, identity_basis(), {0, 0, 0}, property);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    const BloRecord &record = result.value().records[0];
    REQUIRE(record.property.size() == 4);
    REQUIRE(record.property[0] == 0xde);
    REQUIRE(record.property[1] == 0xad);
    REQUIRE(record.property[2] == 0xbe);
    REQUIRE(record.property[3] == 0xef);
}

TEST_CASE("blo: flags are preserved raw, not coerced") {
    Bytes file;
    put_top_level(file, 1, 0xabcd, identity_basis(), {0, 0, 0}, {});
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE(result);
    REQUIRE(result.value().records[0].flags == 0xabcd);
}

TEST_CASE("blo: short input, bad header and missing records are malformed") {
    SECTION("too short") {
        const Bytes bytes = {0x01, 0x04, 0x00};
        auto result = jc_parse_blo(bytes, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().source == "synthetic");
    }
    SECTION("bad file header") {
        Bytes bytes;
        put_u8(bytes, 0x00);
        put_u8(bytes, 0x00);
        put_u8(bytes, 0x00);
        put_u8(bytes, 0x00);
        put_u8(bytes, 0x00);
        put_u32(bytes, 0);
        auto result = jc_parse_blo(bytes, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
    SECTION("header but no records") {
        Bytes bytes;
        put_u8(bytes, 0x01);
        put_u8(bytes, 0x04);
        put_u8(bytes, 0x00);
        put_u8(bytes, 0x01);
        put_u8(bytes, 0x00);
        put_u32(bytes, 0x1234u);
        auto result = jc_parse_blo(bytes, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("no transform") != std::string::npos);
    }
}

TEST_CASE("blo: truncated transform is malformed") {
    Bytes file;
    put_u8(file, 0x01);
    put_u8(file, 0x04);
    put_u8(file, 0x00);
    put_u8(file, 0x01);
    put_u8(file, 0x00);
    put_u32(file, 1);
    put_u8(file, 0x01);
    put_u8(file, 0x05);
    put_u8(file, 0x00);
    put_u16(file, 0);
    put_marker(file);
    put_f32(file, 1.0f); // only one float of the required twelve
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("truncated transform") != std::string::npos);
}

TEST_CASE("blo: non-finite transform value is malformed") {
    Bytes file;
    const std::array<float, 9> basis = {1, 0, 0, 0, 0, 0, 0, 0, 0};
    put_top_level(file, 1, 0, basis, {0, 0, 0}, {});
    // Overwrite the first basis float with a NaN pattern.
    std::uint32_t nan_bits = 0x7fc00000u;
    const std::size_t at = 19; // marker(14)+5 -> first float
    for (int i = 0; i < 4; ++i)
        file[at + i] = static_cast<std::uint8_t>((nan_bits >> (i * 8)) & 0xffu);
    auto result = jc_parse_blo(file, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("non-finite") != std::string::npos);
}

TEST_CASE("blo: record kind names are stable") {
    REQUIRE(std::string_view(jc_blo_record_kind_name(BloRecordKind::TopLevel)) == "top-level");
    REQUIRE(std::string_view(jc_blo_record_kind_name(BloRecordKind::Nested)) == "nested");
    REQUIRE(std::string_view(jc_blo_record_kind_name(BloRecordKind::Unclassified)) ==
            "unclassified");
}

// --- .cgd placement (folded into blo_reader) --------------------------------

namespace {
void put_cgd(Bytes &out, std::uint32_t variant, std::uint32_t transform_count,
             std::uint32_t lod_count, std::span<const std::uint8_t> tail) {
    put_u32(out, 0x83030314u);
    put_u32(out, variant);
    put_u32(out, transform_count);
    put_u32(out, lod_count);
    // 0x10..0x43 remaining header fields (52 bytes of opaque filler).
    for (std::size_t i = 0; i < 0x44 - 0x10; ++i)
        put_u8(out, static_cast<std::uint8_t>(i));
    // transforms: transform_count * 16 floats (row-vector; translation 12..14).
    for (std::uint32_t t = 0; t < transform_count; ++t) {
        for (std::size_t f = 0; f < 16; ++f) {
            float value = 0.0f;
            if (f == 12)
                value = static_cast<float>(t); // translation x = transform index
            put_f32(out, value);
        }
    }
    // lod_indices: transform_count * u16.
    for (std::uint32_t t = 0; t < transform_count; ++t)
        put_u16(out, static_cast<std::uint16_t>(t * 2));
    put_raw(out, tail);
}
} // namespace

TEST_CASE("cgd: header, transforms, lod indices and tail .lod strings decode") {
    Bytes tail;
    put_u8(tail, 'm');
    put_u8(tail, 'o');
    put_u8(tail, 'd');
    put_u8(tail, 'e');
    put_u8(tail, 'l');
    put_u8(tail, 's');
    put_u8(tail, '\\');
    put_u8(tail, 'x');
    put_u8(tail, '.');
    put_u8(tail, 'l');
    put_u8(tail, 'o');
    put_u8(tail, 'd');
    put_u8(tail, 0); // NUL terminator
    Bytes file;
    put_cgd(file, 1, 2, 1, tail);
    auto result = jc_parse_cgd(file, "synthetic");
    REQUIRE(result);
    const CgdFile &cgd = result.value();
    REQUIRE(cgd.provenance == JCProvenance::decoded);
    REQUIRE(cgd.variant == 1);
    REQUIRE(cgd.transform_count == 2);
    REQUIRE(cgd.lod_count == 1);
    REQUIRE(cgd.transforms.size() == 2);
    REQUIRE(cgd.transforms[0].matrix[12] == 0.0f);
    REQUIRE(cgd.transforms[1].matrix[12] == 1.0f); // translation x = index
    REQUIRE(cgd.lod_indices.size() == 2);
    REQUIRE(cgd.lod_indices[0] == 0);
    REQUIRE(cgd.lod_indices[1] == 2);
    REQUIRE(cgd.lod_strings.size() == 1);
    REQUIRE(cgd.lod_strings[0] == "models\\x.lod");
    REQUIRE_FALSE(cgd.tail.empty());
    REQUIRE(cgd.header_remaining.size() == 0x44 - 0x10);
}

TEST_CASE("cgd: bad magic, short input and bad variant are malformed") {
    SECTION("bad magic") {
        Bytes file;
        put_u32(file, 0x12345678u);
        for (int i = 0; i < 0x40; ++i)
            put_u8(file, 0);
        auto result = jc_parse_cgd(file, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("magic") != std::string::npos);
    }
    SECTION("too short") {
        const Bytes file = {0x14, 0x03, 0x03, 0x83};
        auto result = jc_parse_cgd(file, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
    SECTION("bad variant") {
        Bytes file;
        put_cgd(file, 7, 0, 0, {});
        auto result = jc_parse_cgd(file, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("variant") != std::string::npos);
    }
    SECTION("truncated transform table") {
        Bytes file;
        put_u32(file, 0x83030314u);
        put_u32(file, 1);
        put_u32(file, 99); // transform_count far beyond the input
        put_u32(file, 0);
        for (std::size_t i = 0; i < 0x40; ++i)
            put_u8(file, 0);
        auto result = jc_parse_cgd(file, "synthetic");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("corpus: every shipped .blo instance container parses with zero failures",
          "[blo][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10.2). The
    // installation is read-only throughout; only counts are retained. Enabled
    // only when JC_GAME_ROOT is set; it skips itself otherwise.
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

    // Reference census: docs/decoding-reference.md section 1.2 / section 12
    // ("Names inside SARCs: .blo 1,232"). Distinct names; raw entries are
    // duplicated across SARC records and many are size-0 stubs.
    constexpr std::uint64_t kReferenceDistinctBlo = 1232;

    std::uint64_t total = 0;
    std::uint64_t empty = 0;
    std::uint64_t variant = 0;   // nonzero, no instance-container header
    std::uint64_t no_marker = 0; // header, but no transform markers (logic/GUI .blo)
    std::uint64_t parsed = 0;
    std::uint64_t failures = 0;
    std::uint64_t damageable_records = 0;
    std::set<std::string> distinct;
    std::vector<std::string> first_failures;

    for (const PcTabRecord &record : reader.value().table().records()) {
        // Only SARC containers carry named `.blo` entries; top-level records
        // carry no names and are skipped (docs/decoding-reference.md 1.2).
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value())
            continue;
        auto sarc = reader.value().read_sarc(record);
        REQUIRE(sarc);
        for (const SarcEntry &entry : sarc.value().entries()) {
            const std::string name(entry.name);
            if (name.size() < 4)
                continue;
            std::string extension = name.substr(name.size() - 4);
            for (char &c : extension)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            if (extension != ".blo")
                continue;
            ++total;
            std::string lower = name;
            for (char &c : lower)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            distinct.insert(lower);

            const std::span<const std::uint8_t> payload = sarc.value().entry_data(entry.index);
            if (payload.empty()) {
                ++empty;
                continue;
            }
            static constexpr std::uint8_t kBloFileHeader[5] = {0x01, 0x04, 0x00, 0x01, 0x00};
            const bool has_header =
                payload.size() >= 9 && std::memcmp(payload.data(), kBloFileHeader, 5) == 0;
            if (!has_header) {
                ++variant; // PhysicsParams guid chunk / inst-terminator fragment
                continue;
            }
            // Count transform markers so a marker-bearing failure is never
            // hidden in the logic/GUI (no-marker) category.
            std::uint64_t markers = 0;
            for (std::size_t i = 0; i + 5 <= payload.size(); ++i)
                if (std::memcmp(payload.data() + i, "\xb1\xef\xca\x0a\x08", 5) == 0)
                    ++markers;
            auto result = jc_parse_blo(payload, name);
            if (!result) {
                if (markers == 0) {
                    // A header-bearing .blo with no transform marker is a
                    // logic/GUI container, not a world-instance container; it
                    // is not a structural failure of the instance reader.
                    ++no_marker;
                } else {
                    ++failures;
                    if (first_failures.size() < 8)
                        first_failures.push_back(name + ": " + result.error().reason);
                }
                continue;
            }
            ++parsed;
            for (const BloRecord &blo_record : result.value().records)
                if (blo_record.damageable)
                    ++damageable_records;
        }
    }

    if (failures != 0) {
        for (const std::string &failure : first_failures)
            INFO("blo parse failure: " << failure);
    }
    INFO("blo raw=" << total << " distinct=" << distinct.size() << " empty=" << empty
                    << " variant=" << variant << " no_marker=" << no_marker << " parsed=" << parsed
                    << " failures=" << failures << " damageable_records=" << damageable_records);
    // Zero structural failures: every header-bearing .blo that contains
    // transform markers must parse.
    REQUIRE(failures == 0);
    REQUIRE(parsed + no_marker + empty + variant + failures == total);
    REQUIRE(distinct.size() == kReferenceDistinctBlo);
    REQUIRE(parsed > 0);
}
